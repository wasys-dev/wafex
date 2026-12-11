// SPDX-License-Identifier: MIT
#include "ThunkLibs/libvulkan/VulkanBridgeABI.h"
#include "ThunkLibs/libvulkan/VulkanBridgeRuntime.h"
#include "ThunkLibs/libvulkan/VulkanDirtyPageDiff.h"
#include "ThunkLibs/libvulkan/VulkanGuestMapAlloc.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                          \
    }                                                                        \
  } while (0)

struct ReadbackMockState {
  uint32_t calls = 0;
  uint32_t last_buffer_id = 0;
  uint64_t last_offset = 0;
  uint32_t last_size = 0;
  uint8_t fill_byte = 0xAB;
  int32_t rc = 0;
  bool return_byte_count = false;
};
static ReadbackMockState g_readback_mock;

extern "C" int32_t fex_gpu_buffer_readback(int32_t ctx_handle, uint32_t buffer_id, uint64_t offset,
                                           uint64_t dst_ptr, uint32_t size_bytes) {
  (void)ctx_handle;
  ++g_readback_mock.calls;
  g_readback_mock.last_buffer_id = buffer_id;
  g_readback_mock.last_offset = offset;
  g_readback_mock.last_size = size_bytes;
  if (g_readback_mock.rc >= 0 && dst_ptr != 0 && size_bytes > 0) {
    std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(dst_ptr)),
                g_readback_mock.fill_byte, size_bytes);
  }
  return (g_readback_mock.rc == 0 && g_readback_mock.return_byte_count)
             ? static_cast<int32_t>(size_bytes)
             : g_readback_mock.rc;
}

namespace {

struct DecodedVkCmd {
  uint16_t type = 0;
  uint16_t flags = 0;
  uint32_t size_bytes = 0;
  uint32_t w0 = 0;
  uint32_t w1 = 0;
  uint64_t u64_2 = 0;
  uint64_t u64_3 = 0;
  std::vector<uint8_t> raw;
};

struct MockVkGpuState {
  int32_t next_ctx = 200;
  int create_calls = 0;
  int destroy_calls = 0;
  int submit_calls = 0;
  int fail_next_submit_ebadf = 0;
  uint32_t last_flags = 0;
  FexGpuCmdRingHeader* ring_hdr = nullptr;
  const uint8_t* staging = nullptr;
  std::vector<DecodedVkCmd> decoded;
};

int32_t MockCreate(int32_t disp_handle, uint64_t cmd_ring_ptr, uint32_t cmd_ring_bytes,
                   uint64_t staging_ptr, uint32_t staging_bytes, void* userdata) {
  (void)disp_handle;
  (void)cmd_ring_bytes;
  (void)staging_bytes;
  auto* st = static_cast<MockVkGpuState*>(userdata);
  ++st->create_calls;
  st->ring_hdr = reinterpret_cast<FexGpuCmdRingHeader*>(static_cast<uintptr_t>(cmd_ring_ptr));
  st->staging = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(staging_ptr));
  return st->next_ctx++;
}

int32_t MockDestroy(int32_t ctx_handle, void* userdata) {
  (void)ctx_handle;
  auto* st = static_cast<MockVkGpuState*>(userdata);
  ++st->destroy_calls;
  return 0;
}

int32_t MockSubmit(int32_t ctx_handle, uint32_t write_offset, uint32_t flags, void* userdata) {
  (void)ctx_handle;
  auto* st = static_cast<MockVkGpuState*>(userdata);
  ++st->submit_calls;
  st->last_flags = flags;
  if (st->fail_next_submit_ebadf > 0) {
    --st->fail_next_submit_ebadf;
    return -9;
  }

  auto* hdr = st->ring_hdr;
  CHECK(hdr != nullptr);
  CHECK(hdr->magic == FEX_GPU_RING_MAGIC);
  const uint8_t* data = reinterpret_cast<const uint8_t*>(hdr) + hdr->data_offset;
  uint32_t r = hdr->read_offset;
  const uint32_t cap = hdr->data_bytes;

  while (r != write_offset) {
    FexGpuCmdHeader pkt{};
    std::memcpy(&pkt, data + r, sizeof(pkt));
    CHECK(pkt.size_bytes >= sizeof(FexGpuCmdHeader));
    CHECK((pkt.size_bytes % FEX_GPU_CMD_ALIGN) == 0u);
    if (pkt.type != FEX_GPU_CMD_NOP) {
      DecodedVkCmd cmd{};
      cmd.type = pkt.type;
      cmd.flags = pkt.flags;
      cmd.size_bytes = pkt.size_bytes;
      if (pkt.size_bytes >= 16u) {
        std::memcpy(&cmd.w0, data + r + 8u, sizeof(uint32_t));
        std::memcpy(&cmd.w1, data + r + 12u, sizeof(uint32_t));
      }
      if (pkt.size_bytes >= 24u) {
        std::memcpy(&cmd.u64_2, data + r + 16u, sizeof(uint64_t));
      }
      if (pkt.size_bytes >= 32u) {
        std::memcpy(&cmd.u64_3, data + r + 24u, sizeof(uint64_t));
      }
      cmd.raw.assign(data + r, data + r + pkt.size_bytes);
      st->decoded.push_back(std::move(cmd));
    }
    r = (r + pkt.size_bytes) % cap;
  }
  hdr->read_offset = r;
  return 0;
}

} // namespace

int main() {
  fex::vk::ResetVulkanBridgeForTesting();
  MockVkGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkCreateInstance") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkEnumeratePhysicalDeviceGroups") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkEnumeratePhysicalDeviceGroupsKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkCreateXcbSurfaceKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceXcbPresentationSupportKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkCreateXlibSurfaceKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceXlibPresentationSupportKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkCreateWaylandSurfaceKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceWaylandPresentationSupportKHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceProperties2") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceProperties2KHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFeatures2") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFeatures2KHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceMemoryProperties2") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceMemoryProperties2KHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFormatProperties2") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFormatProperties2KHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceImageFormatProperties2") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceImageFormatProperties2KHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceQueueFamilyProperties2") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceQueueFamilyProperties2KHR") != nullptr);
  CHECK(fex_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(nullptr, "vkCmdDispatch") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(nullptr, "vkQueuePresentKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(nullptr, "vkGetSwapchainImagesKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(nullptr, "vkCmdSetViewport") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(nullptr, "vkCreateFence") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(nullptr, "vkGetImageSubresourceLayout") != nullptr);
  const char* kRequiredDevProcs[] = {
      "vkCmdBindVertexBuffers2",
      "vkCmdBindVertexBuffers2EXT",
      "vkCmdSetCullMode",
      "vkCmdSetCullModeEXT",
      "vkCmdSetFrontFace",
      "vkCmdSetFrontFaceEXT",
      "vkCmdSetPrimitiveTopology",
      "vkCmdSetPrimitiveTopologyEXT",
      "vkCmdSetDepthTestEnable",
      "vkCmdSetDepthTestEnableEXT",
      "vkCmdSetDepthWriteEnable",
      "vkCmdSetDepthWriteEnableEXT",
      "vkCmdSetDepthCompareOp",
      "vkCmdSetDepthCompareOpEXT",
      "vkCmdSetStencilTestEnable",
      "vkCmdSetStencilTestEnableEXT",
      "vkCreateRenderPass2",
      "vkCreateRenderPass2KHR",
      "vkCmdBeginRenderPass2",
      "vkCmdBeginRenderPass2KHR",
      "vkCmdNextSubpass2",
      "vkCmdNextSubpass2KHR",
      "vkCmdEndRenderPass2",
      "vkCmdEndRenderPass2KHR",
      "vkResetQueryPool",
      "vkResetQueryPoolEXT",
  };
  for (const char* name : kRequiredDevProcs) {
    CHECK(fex_vkGetDeviceProcAddr(nullptr, name) != nullptr);
  }

  uint32_t inst_ver = 0;
  CHECK(fex_vkEnumerateInstanceVersion(&inst_ver) == VK_SUCCESS && inst_ver != 0);

  uint32_t inst_ext_count = 0;
  CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, nullptr) == VK_SUCCESS && inst_ext_count >= 4);
  std::vector<VkExtensionProperties> inst_exts(inst_ext_count);
  CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, inst_exts.data()) == VK_SUCCESS);
  auto has_required_ext = [](const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
      if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
  };
  const char* kRequiredInstExts[] = {
      "VK_KHR_surface",
      "VK_KHR_xlib_surface",
      "VK_KHR_xcb_surface",
      "VK_KHR_wayland_surface",
      "VK_KHR_get_physical_device_properties2",
      "VK_KHR_external_memory_capabilities",
      "VK_KHR_external_semaphore_capabilities",
  };
  for (const char* name : kRequiredInstExts) {
    CHECK(has_required_ext(inst_exts, name));
  }
  uint32_t layer_count = 99;
  CHECK(fex_vkEnumerateInstanceLayerProperties(&layer_count, nullptr) == VK_SUCCESS && layer_count == 0);

  VkApplicationInfo app_info{0, nullptr, "vk-test", 1, "fex", 1, VK_MAKE_API_VERSION(0, 1, 2, 0)};
  VkInstanceCreateInfo ici{0, nullptr, 0, &app_info, 0, nullptr, 0, nullptr};
  VkInstance inst = nullptr;
  CHECK(fex_vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS && inst != nullptr);

  uint32_t phys_count = 0;
  CHECK(fex_vkEnumeratePhysicalDevices(inst, &phys_count, nullptr) == VK_SUCCESS && phys_count == 1);
  VkPhysicalDevice phys = nullptr;
  CHECK(fex_vkEnumeratePhysicalDevices(inst, &phys_count, &phys) == VK_SUCCESS && phys != nullptr);

  VkPhysicalDeviceProperties props{};
  fex_vkGetPhysicalDeviceProperties(phys, &props);
  CHECK(props.deviceID == 0xFE86u);

  uint32_t qf_count = 0;
  fex_vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
  CHECK(qf_count == 1);
  VkQueueFamilyProperties qf_props{};
  fex_vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, &qf_props);
  CHECK((qf_props.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0);

  VkPhysicalDeviceMemoryProperties mem_props{};
  fex_vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
  CHECK(mem_props.memoryTypeCount == 2);

  VkPhysicalDeviceFeatures feats{};
  fex_vkGetPhysicalDeviceFeatures(phys, &feats);
  uint32_t dev_ext_count = 0;
  CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &dev_ext_count, nullptr) == VK_SUCCESS && dev_ext_count >= 1);
  std::vector<VkExtensionProperties> dev_exts(dev_ext_count);
  CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &dev_ext_count, dev_exts.data()) == VK_SUCCESS);
  const char* kRequiredDevExts[] = {
      "VK_KHR_swapchain",
      "VK_KHR_maintenance1",
      "VK_KHR_maintenance2",
      "VK_KHR_maintenance3",
      "VK_KHR_maintenance4",
      "VK_KHR_imageless_framebuffer",
      "VK_KHR_dedicated_allocation",
      "VK_KHR_get_memory_requirements2",
      "VK_KHR_image_format_list",
      "VK_KHR_sampler_mirror_clamp_to_edge",
      "VK_KHR_shader_draw_parameters",
      "VK_KHR_create_renderpass2",
      "VK_KHR_depth_stencil_resolve",
      "VK_KHR_timeline_semaphore",
      "VK_EXT_extended_dynamic_state",
      "VK_EXT_extended_dynamic_state2",
      "VK_EXT_robustness2",
      "VK_EXT_custom_border_color",
      "VK_KHR_driver_properties",
  };
  for (const char* name : kRequiredDevExts) {
    CHECK(has_required_ext(dev_exts, name));
  }
  for (const auto& ext : dev_exts) {
    CHECK(ext.specVersion > 0u);
  }
  for (size_t i = 0; i < dev_exts.size(); ++i) {
    for (size_t j = i + 1; j < dev_exts.size(); ++j) {
      CHECK(std::strcmp(dev_exts[i].extensionName, dev_exts[j].extensionName) != 0);
    }
  }

  VkHeadlessSurfaceCreateInfoEXT hsci{0, nullptr, 0};
  VkSurfaceKHR surface = nullptr;
  CHECK(fex_vkCreateHeadlessSurfaceEXT(inst, &hsci, nullptr, &surface) == VK_SUCCESS && surface != nullptr);

  CHECK(fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(phys, 0, nullptr, 0) == VK_TRUE);
  VkXcbSurfaceCreateInfoKHR xcb_sci{0, nullptr, 0, nullptr, 1u};
  VkSurfaceKHR xcb_surface = nullptr;
  CHECK(fex_vkCreateXcbSurfaceKHR(inst, &xcb_sci, nullptr, &xcb_surface) == VK_SUCCESS && xcb_surface != nullptr);
  fex_vkDestroySurfaceKHR(inst, xcb_surface, nullptr);
  VkBool32 surf_supported = VK_FALSE;
  CHECK(fex_vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0, surface, &surf_supported) == VK_SUCCESS && surf_supported == VK_TRUE);
  VkSurfaceCapabilitiesKHR surf_caps{};
  CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &surf_caps) == VK_SUCCESS &&
        surf_caps.minImageCount >= 2 && surf_caps.maxImageCount >= 4 &&
        (surf_caps.supportedUsageFlags & 0x16u) == 0x16u &&
        (surf_caps.supportedCompositeAlpha & 1u) != 0u);
  uint32_t fmt_count = 0;
  CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, nullptr) == VK_SUCCESS && fmt_count >= 3);
  std::vector<VkSurfaceFormatKHR> fmts(fmt_count);
  CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, fmts.data()) == VK_SUCCESS);
  auto has_surface_fmt = [&](uint32_t target_fmt) {
    for (const auto& f : fmts) {
      if (f.format == target_fmt) return true;
    }
    return false;
  };
  CHECK(has_surface_fmt(44u /* VK_FORMAT_B8G8R8A8_UNORM */));
  CHECK(has_surface_fmt(37u /* VK_FORMAT_R8G8B8A8_UNORM */));
  CHECK(has_surface_fmt(50u /* VK_FORMAT_B8G8R8A8_SRGB */));
  uint32_t pm_count = 0;
  CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, nullptr) == VK_SUCCESS && pm_count >= 1);
  std::vector<uint32_t> pms(pm_count);
  CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, pms.data()) == VK_SUCCESS);

  float qprio = 1.0f;
  VkDeviceQueueCreateInfo qci{0, nullptr, 0, 0, 1, &qprio};
  VkDeviceCreateInfo dci{0, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr};
  VkDevice dev = nullptr;
  CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS && dev != nullptr);
  CHECK(mock.create_calls == 1);

  VkQueue queue = nullptr;
  fex_vkGetDeviceQueue(dev, 0, 0, &queue);
  CHECK(queue != nullptr);

  VkSwapchainCreateInfoKHR sci{};
  sci.minImageCount = 2;
  sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
  sci.imageExtent = {640, 480};
  sci.imageArrayLayers = 1;
  VkSwapchainKHR swapchain = nullptr;
  CHECK(fex_vkCreateSwapchainKHR(dev, &sci, nullptr, &swapchain) == VK_SUCCESS);

  uint32_t sc_img_count = 0;
  CHECK(fex_vkGetSwapchainImagesKHR(dev, swapchain, &sc_img_count, nullptr) == VK_SUCCESS && sc_img_count >= 2);
  std::vector<VkImage> sc_imgs(sc_img_count);
  CHECK(fex_vkGetSwapchainImagesKHR(dev, swapchain, &sc_img_count, sc_imgs.data()) == VK_SUCCESS && sc_imgs[0] != nullptr);

  VkImageCreateInfo img_ci{0, nullptr, 0, 1, VK_FORMAT_B8G8R8A8_UNORM, {64, 64, 1}, 1, 1, 1, 0, 0x10u, 0, 0, nullptr, 0};
  VkImage tex_img = nullptr;
  CHECK(fex_vkCreateImage(dev, &img_ci, nullptr, &tex_img) == VK_SUCCESS && tex_img != nullptr);
  VkMemoryRequirements img_req{};
  fex_vkGetImageMemoryRequirements(dev, tex_img, &img_req);
  CHECK(img_req.size >= 64 * 64 * 4);
  VkMemoryAllocateInfo img_mai{0, nullptr, img_req.size, 0};
  VkDeviceMemory img_mem = nullptr;
  CHECK(fex_vkAllocateMemory(dev, &img_mai, nullptr, &img_mem) == VK_SUCCESS);
  CHECK(fex_vkBindImageMemory(dev, tex_img, img_mem, 0) == VK_SUCCESS);
  VkImageViewCreateInfo iv_ci{0, nullptr, 0, tex_img, 1, VK_FORMAT_B8G8R8A8_UNORM, {0, 0, 0, 0}, {1, 0, 1, 0, 1}};
  VkImageView tex_view = nullptr;
  CHECK(fex_vkCreateImageView(dev, &iv_ci, nullptr, &tex_view) == VK_SUCCESS && tex_view != nullptr);
  VkSamplerCreateInfo smp_ci{0, nullptr, 0, 1, 1, 0, 0, 0, 0, 0.0f, VK_FALSE, 1.0f, VK_FALSE, 0, 0.0f, 1.0f, 0, VK_FALSE};
  VkSampler smp = nullptr;
  CHECK(fex_vkCreateSampler(dev, &smp_ci, nullptr, &smp) == VK_SUCCESS && smp != nullptr);

  VkSubresourceLayout sub_layout{};
  fex_vkGetImageSubresourceLayout(dev, tex_img, nullptr, &sub_layout);
  CHECK(sub_layout.rowPitch == 64u * 4u);
  void* img_mapped = nullptr;
  CHECK(fex_vkMapMemory(dev, img_mem, 0, 64 * 4, 0, &img_mapped) == VK_SUCCESS && img_mapped != nullptr);
  std::memset(img_mapped, 0xAA, 64 * 4);
  VkMappedMemoryRange img_range{0, nullptr, img_mem, 0, 64 * 4};
  CHECK(fex_vkFlushMappedMemoryRanges(dev, 1, &img_range) == VK_SUCCESS);
  fex_vkUnmapMemory(dev, img_mem);

  VkFence fence = nullptr;
  VkSemaphore sem = nullptr;
  VkRenderPass rp = nullptr;
  VkFramebuffer fb = nullptr;
  VkPipelineCache pc = nullptr;
  CHECK(fex_vkCreateFence(dev, nullptr, nullptr, &fence) == VK_SUCCESS && fence != nullptr);
  CHECK(fex_vkCreateSemaphore(dev, nullptr, nullptr, &sem) == VK_SUCCESS && sem != nullptr);
  CHECK(fex_vkCreateRenderPass(dev, nullptr, nullptr, &rp) == VK_SUCCESS && rp != nullptr);
  CHECK(fex_vkCreateFramebuffer(dev, nullptr, nullptr, &fb) == VK_SUCCESS && fb != nullptr);
  CHECK(fex_vkCreatePipelineCache(dev, nullptr, nullptr, &pc) == VK_SUCCESS && pc != nullptr);

  uint32_t img_idx = 99;
  CHECK(fex_vkAcquireNextImageKHR(dev, swapchain, ~0ULL, nullptr, nullptr, &img_idx) == VK_SUCCESS);
  CHECK(img_idx == 0);

  // Mapped staging buffer write -> vkFlushMappedMemoryRanges
  VkBufferCreateInfo bci{};
  bci.size = 64;
  bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  VkBuffer buf = nullptr;
  CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf) == VK_SUCCESS);
  VkMemoryAllocateInfo mai{0, nullptr, 64, 1};
  VkDeviceMemory mem = nullptr;
  CHECK(fex_vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS);
  CHECK(fex_vkBindBufferMemory(dev, buf, mem, 0) == VK_SUCCESS);

  void* mapped = nullptr;
  CHECK(fex_vkMapMemory(dev, mem, 0, 64, 0, &mapped) == VK_SUCCESS && mapped != nullptr);
  const uint32_t payload[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
  std::memcpy(mapped, payload, sizeof(payload));
  VkMappedMemoryRange range{0, nullptr, mem, 0, 16};
  CHECK(fex_vkFlushMappedMemoryRanges(dev, 1, &range) == VK_SUCCESS);
  const uint32_t shadow_payload[4] = {0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u};
  CHECK(fex_vkUploadMappedRange(dev, mem, 16, sizeof(shadow_payload), shadow_payload) == VK_SUCCESS);
  fex_vkUnmapMemory(dev, mem);

  // Shaders & Pipelines
  const uint32_t spirv_words[4] = {0x07230203u, 0x00010000u, 0u, 1u};
  VkShaderModuleCreateInfo smci{0, nullptr, 0, sizeof(spirv_words), spirv_words};
  VkShaderModule cs_mod = nullptr, vs_mod = nullptr, fs_mod = nullptr;
  CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &cs_mod) == VK_SUCCESS);
  CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &vs_mod) == VK_SUCCESS);
  CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &fs_mod) == VK_SUCCESS);

  VkDescriptorSetLayoutBinding ds_binding{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dslci{0, nullptr, 0, 1, &ds_binding};
  VkDescriptorSetLayout dsl = nullptr;
  CHECK(fex_vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS && dsl != nullptr);

  VkDescriptorPoolSize pool_sz{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
  VkDescriptorPoolCreateInfo dpci{0, nullptr, 0, 1, 1, &pool_sz};
  VkDescriptorPool dpool = nullptr;
  CHECK(fex_vkCreateDescriptorPool(dev, &dpci, nullptr, &dpool) == VK_SUCCESS && dpool != nullptr);

  VkDescriptorSetAllocateInfo dsai{0, nullptr, dpool, 1, &dsl};
  VkDescriptorSet dset = nullptr;
  CHECK(fex_vkAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS && dset != nullptr);

  VkDescriptorBufferInfo dbi{buf, 0, 64};
  VkWriteDescriptorSet wds{0, nullptr, dset, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &dbi, nullptr};
  fex_vkUpdateDescriptorSets(dev, 1, &wds, 0, nullptr);

  VkDescriptorImageInfo dii{smp, tex_view, 0};
  VkWriteDescriptorSet wds_img{0, nullptr, dset, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii, nullptr, nullptr};
  fex_vkUpdateDescriptorSets(dev, 1, &wds_img, 0, nullptr);

  VkPipelineLayoutCreateInfo plci{0, nullptr, 0, 1, &dsl, 0, nullptr};
  VkPipelineLayout playout = nullptr;
  CHECK(fex_vkCreatePipelineLayout(dev, &plci, nullptr, &playout) == VK_SUCCESS);

  VkComputePipelineCreateInfo cpci{};
  cpci.stage = {0, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs_mod, "main", nullptr};
  cpci.layout = playout;
  VkPipeline compute_pipe = nullptr;
  CHECK(fex_vkCreateComputePipelines(dev, nullptr, 1, &cpci, nullptr, &compute_pipe) == VK_SUCCESS);

  VkPipelineShaderStageCreateInfo stages[2] = {
      {0, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod, "main", nullptr},
      {0, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_mod, "main", nullptr},
  };
  VkVertexInputBindingDescription vib{0, 24, 0};
  VkVertexInputAttributeDescription via[2] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12},
  };
  VkPipelineVertexInputStateCreateInfo vi{0, nullptr, 0, 1, &vib, 2, via};
  VkPipelineRasterizationStateCreateInfo rs{0, nullptr, 0, VK_FALSE, VK_FALSE, 0, VK_CULL_MODE_BACK_BIT, 0, VK_FALSE, 0.0f, 0.0f, 0.0f, 1.0f};
  VkPipelineDepthStencilStateCreateInfo ds{};
  ds.depthTestEnable = VK_TRUE;
  ds.depthWriteEnable = VK_TRUE;
  ds.depthCompareOp = 1;
  VkGraphicsPipelineCreateInfo gpci{};
  gpci.stageCount = 2;
  gpci.pStages = stages;
  gpci.pVertexInputState = &vi;
  gpci.pRasterizationState = &rs;
  gpci.pDepthStencilState = &ds;
  gpci.layout = playout;
  VkPipeline graphics_pipe = nullptr;
  CHECK(fex_vkCreateGraphicsPipelines(dev, nullptr, 1, &gpci, nullptr, &graphics_pipe) == VK_SUCCESS);

  // Record compute dispatch + graphics render pass
  VkCommandPoolCreateInfo cp_info{0, nullptr, 0, 0};
  VkCommandPool pool = nullptr;
  CHECK(fex_vkCreateCommandPool(dev, &cp_info, nullptr, &pool) == VK_SUCCESS);
  VkCommandBufferAllocateInfo cb_alloc{0, nullptr, pool, 0, 1};
  VkCommandBuffer cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &cmd) == VK_SUCCESS);

  VkCommandBufferBeginInfo cbbi{0, nullptr, 0, nullptr};
  CHECK(fex_vkBeginCommandBuffer(cmd, &cbbi) == VK_SUCCESS);
  fex_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compute_pipe);
  fex_vkCmdDispatch(cmd, 4, 1, 1);

  VkClearValue clear_val{{{0.2f, 0.4f, 0.6f, 1.0f}}};
  VkRenderPassBeginInfo rpbi{0, nullptr, nullptr, nullptr, {{0, 0}, {640, 480}}, 1, &clear_val};
  fex_vkCmdBeginRenderPass(cmd, &rpbi, 0);
  fex_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipe);
  VkViewport vp{0.0f, 0.0f, 640.0f, 480.0f, 0.0f, 1.0f};
  fex_vkCmdSetViewport(cmd, 0, 1, &vp);
  VkRect2D sc_rect{{0, 0}, {640, 480}};
  fex_vkCmdSetScissor(cmd, 0, 1, &sc_rect);
  fex_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, nullptr);
  VkDeviceSize voff = 0;
  fex_vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &voff);
  fex_vkCmdBindIndexBuffer(cmd, buf, 0, VK_INDEX_TYPE_UINT16);
  fex_vkCmdDraw(cmd, 3, 1, 0, 0);
  fex_vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0);
  fex_vkCmdEndRenderPass(cmd);
  CHECK(fex_vkEndCommandBuffer(cmd) == VK_SUCCESS);

  CHECK(mock.submit_calls == 0);

  VkSubmitInfo submit_info{0, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &submit_info, nullptr) == VK_SUCCESS);
  CHECK(mock.submit_calls == 1);
  CHECK(mock.last_flags == FEX_GPU_SUBMIT_NONE);

  // Verify compute dispatch, 3D descriptor/index/draw_indexed, and vkcube opcodes arrived!
  bool saw_upload = false, saw_img_upload = false, saw_sampler = false, saw_vp = false, saw_sc = false;
  bool saw_dispatch = false, saw_draw = false, saw_submit = false;
  bool saw_bind_group = false, saw_bind_ds = false, saw_bind_idx = false, saw_draw_idx = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING) saw_upload = true;
    if (c.type == FEX_GPU_VK_CMD_UPLOAD_IMAGE_STAGING) saw_img_upload = true;
    if (c.type == FEX_GPU_VK_CMD_CREATE_SAMPLER) saw_sampler = true;
    if (c.type == FEX_GPU_VK_CMD_SET_VIEWPORT) saw_vp = true;
    if (c.type == FEX_GPU_VK_CMD_SET_SCISSOR) saw_sc = true;
    if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP) saw_bind_group = true;
    if (c.type == FEX_GPU_VK_CMD_BIND_BIND_GROUP) saw_bind_ds = true;
    if (c.type == FEX_GPU_VK_CMD_BIND_INDEX_BUFFER) saw_bind_idx = true;
    if (c.type == FEX_GPU_VK_CMD_DRAW_INDEXED && c.w0 == 36u) saw_draw_idx = true;
    if (c.type == FEX_GPU_VK_CMD_DISPATCH && c.w0 == 4u) saw_dispatch = true;
    if (c.type == FEX_GPU_VK_CMD_DRAW && c.w0 == 3u) saw_draw = true;
    if (c.type == FEX_GPU_VK_CMD_QUEUE_SUBMIT && c.w1 == 1u) saw_submit = true;
  }
  CHECK(saw_upload && saw_img_upload && saw_sampler && saw_vp && saw_sc &&
        saw_bind_group && saw_bind_ds && saw_bind_idx && saw_draw_idx &&
        saw_dispatch && saw_draw && saw_submit);

  fex_vkDestroyDescriptorPool(dev, dpool, nullptr);
  fex_vkDestroyDescriptorSetLayout(dev, dsl, nullptr);

  VkResult present_res = VK_ERROR_INITIALIZATION_FAILED;
  VkPresentInfoKHR pi{0, nullptr, 0, nullptr, 1, &swapchain, &img_idx, &present_res};
  CHECK(fex_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS && present_res == VK_SUCCESS);
  CHECK(mock.submit_calls == 2);
  CHECK(mock.last_flags == FEX_GPU_SUBMIT_PRESENT);
  CHECK(mock.decoded.back().type == FEX_GPU_VK_CMD_QUEUE_PRESENT);

  // Wave 40: verify DXVK R8G8B8A8_UNORM swapchain + AcquireNextImageKHR + QueuePresentKHR.
  VkSwapchainCreateInfoKHR dxvk_sci{};
  dxvk_sci.minImageCount = 2;
  dxvk_sci.imageFormat = 37u /* VK_FORMAT_R8G8B8A8_UNORM */;
  dxvk_sci.imageExtent = {256, 256};
  dxvk_sci.imageArrayLayers = 1;
  VkSwapchainKHR dxvk_sc = nullptr;
  CHECK(fex_vkCreateSwapchainKHR(dev, &dxvk_sci, nullptr, &dxvk_sc) == VK_SUCCESS && dxvk_sc != nullptr);
  uint32_t dxvk_img_count = 0;
  CHECK(fex_vkGetSwapchainImagesKHR(dev, dxvk_sc, &dxvk_img_count, nullptr) == VK_SUCCESS && dxvk_img_count >= 2);
  uint32_t dxvk_img_idx = 99u;
  CHECK(fex_vkAcquireNextImageKHR(dev, dxvk_sc, UINT64_MAX, nullptr, nullptr, &dxvk_img_idx) == VK_SUCCESS &&
        dxvk_img_idx == 0u);
  VkResult dxvk_present_res = VK_ERROR_INITIALIZATION_FAILED;
  VkPresentInfoKHR dxvk_pi{0, nullptr, 0, nullptr, 1, &dxvk_sc, &dxvk_img_idx, &dxvk_present_res};
  CHECK(fex_vkQueuePresentKHR(queue, &dxvk_pi) == VK_SUCCESS && dxvk_present_res == VK_SUCCESS);
  fex_vkDestroySwapchainKHR(dev, dxvk_sc, nullptr);

  CHECK(fex_vkWaitForFences(dev, 0, nullptr, VK_TRUE, ~0ULL) == VK_SUCCESS);
  CHECK(fex_vkResetFences(dev, 0, nullptr) == VK_SUCCESS);
  CHECK(fex_vkQueueWaitIdle(queue) == VK_SUCCESS);
  CHECK(fex_vkDeviceWaitIdle(dev) == VK_SUCCESS);

  // Test vkgears additions: vkGetDeviceQueue2, pipeline flags/attribs, vkCmdPushConstants (0x120), vkCmdUpdateBuffer (0x105).
  VkQueue q2 = nullptr;
  VkDeviceQueueInfo2 qi2{0, nullptr, 0, 0, 0};
  fex_vkGetDeviceQueue2(dev, &qi2, &q2);
  CHECK(q2 != nullptr);

  VkVertexInputBindingDescription vb_desc{0, 36, 0};
  VkVertexInputAttributeDescription va_descs[3] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
      {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 12},
      {2, 0, VK_FORMAT_R32G32_SFLOAT, 28},
  };
  VkPipelineVertexInputStateCreateInfo vi2{0, nullptr, 0, 1, &vb_desc, 3, va_descs};
  VkPipelineInputAssemblyStateCreateInfo ia2{0, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, 0};
  VkPipelineRasterizationStateCreateInfo rs2{0, nullptr, 0, 0, 0, 0, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_CLOCKWISE, 0, 0, 0, 0, 1.0f};
  VkPipelineColorBlendAttachmentState cba2{VK_TRUE, 0, 0, 0, 0, 0, 0, 0xF};
  VkPipelineColorBlendStateCreateInfo cb2{0, nullptr, 0, 0, 0, 1, &cba2, {0, 0, 0, 0}};
  VkPipelineShaderStageCreateInfo stages2[2] = {
      {0, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod, "main"},
      {0, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_mod, "main"},
  };
  VkGraphicsPipelineCreateInfo gpci2{0, nullptr, 0, 2, stages2, &vi2, &ia2, nullptr, nullptr, &rs2, nullptr, nullptr, &cb2, nullptr, playout, rp, 0, nullptr, -1};
  VkPipeline pipe2 = nullptr;
  CHECK(fex_vkCreateGraphicsPipelines(dev, pc, 1, &gpci2, nullptr, &pipe2) == VK_SUCCESS && pipe2 != nullptr);

  const float pc_vals[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  fex_vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc_vals), pc_vals);
  const uint32_t upd_vals[2] = {0x11223344u, 0x55667788u};
  fex_vkCmdUpdateBuffer(cmd, buf, 16, sizeof(upd_vals), upd_vals);
  CHECK(fex_vkQueueSubmit(queue, 1, &submit_info, nullptr) == VK_SUCCESS);

  bool saw_push = false, saw_pipe2 = false;
  int upd_count = 0;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_PUSH_CONSTANTS && c.w0 != 0u) saw_push = true;
    if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING && c.w0 != 0u) ++upd_count;
    if (c.type == FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE &&
        (c.flags & 0xFu) == (1u | (1u << 1u) | 8u)) {
      saw_pipe2 = true;
    }
  }
  CHECK(saw_push && upd_count >= 2 && saw_pipe2);
  fex_vkDestroyPipeline(dev, pipe2, nullptr);

  // Test 2-binding vertex input + recorded vkCmdBindVertexBuffers(count=2), vkCmdPushConstants, vkCmdUpdateBuffer.
  VkVertexInputBindingDescription vb_sep[2] = {{0, 24, 0}, {1, 24, 0}};
  VkVertexInputAttributeDescription va_sep[2] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
      {1, 1, VK_FORMAT_R32G32B32_SFLOAT, 0},
  };
  VkPipelineVertexInputStateCreateInfo vi_sep{0, nullptr, 0, 2, vb_sep, 2, va_sep};
  VkGraphicsPipelineCreateInfo gpci_sep{0, nullptr, 0, 2, stages2, &vi_sep, &ia2, nullptr, nullptr, &rs2, nullptr, nullptr, nullptr, nullptr, playout, rp, 0, nullptr, -1};
  VkPipeline pipe_sep = nullptr;
  CHECK(fex_vkCreateGraphicsPipelines(dev, pc, 1, &gpci_sep, nullptr, &pipe_sep) == VK_SUCCESS && pipe_sep != nullptr);

  mock.decoded.clear();
  VkCommandBufferBeginInfo cbi_sep{0, nullptr, 0, nullptr};
  CHECK(fex_vkBeginCommandBuffer(cmd, &cbi_sep) == VK_SUCCESS);
  VkBuffer vbs_sep[2] = {buf, buf};
  VkDeviceSize vboffs_sep[2] = {0, 128};
  fex_vkCmdBindVertexBuffers(cmd, 0, 2, vbs_sep, vboffs_sep);
  fex_vkCmdUpdateBuffer(cmd, buf, 64, sizeof(upd_vals), upd_vals);
  fex_vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc_vals), pc_vals);
  CHECK(fex_vkEndCommandBuffer(cmd) == VK_SUCCESS);
  CHECK(fex_vkQueueSubmit(queue, 1, &submit_info, nullptr) == VK_SUCCESS);

  bool saw_sep_pipe = false, saw_same_stride = false, saw_vb0 = false, saw_vb1 = false, saw_rec_push = false, saw_rec_upd = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE && (c.flags & 0x10u) != 0u) {
      saw_sep_pipe = true;
      if ((c.flags & 0x20u) != 0u) saw_same_stride = true;
    }
    if (c.type == FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS && c.w0 == 0u) saw_vb0 = true;
    if (c.type == FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS && c.w0 == 1u) saw_vb1 = true;
    if (c.type == FEX_GPU_VK_CMD_PUSH_CONSTANTS) saw_rec_push = true;
    if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING) saw_rec_upd = true;
  }
  CHECK(saw_sep_pipe && saw_same_stride && saw_vb0 && saw_vb1 && saw_rec_push && saw_rec_upd);
  fex_vkDestroyPipeline(dev, pipe_sep, nullptr);

  // Test vkMapMemory + vkUploadMappedRange + vkUnmapMemory BEFORE vkBindBufferMemory.
  mock.decoded.clear();
  VkBuffer pre_buf = nullptr;
  VkBufferCreateInfo pre_bci{0, nullptr, 0, 64, 0x80u, 0, 0, nullptr};
  CHECK(fex_vkCreateBuffer(dev, &pre_bci, nullptr, &pre_buf) == VK_SUCCESS && pre_buf != nullptr);
  CHECK(fex_vkDeviceWaitIdle(dev) == VK_SUCCESS);
  uint32_t pre_buf_id = 0;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_CREATE_BUFFER && c.w0 != 0u) {
      pre_buf_id = c.w0;
    }
  }
  CHECK(pre_buf_id != 0u);
  VkDeviceMemory pre_mem = nullptr;
  VkMemoryAllocateInfo pre_mai{0, nullptr, 64, 0};
  CHECK(fex_vkAllocateMemory(dev, &pre_mai, nullptr, &pre_mem) == VK_SUCCESS && pre_mem != nullptr);
  const float pre_verts[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  void* pre_mapped = nullptr;
  CHECK(fex_vkMapMemory(dev, pre_mem, 0, 64, 0, &pre_mapped) == VK_SUCCESS);
  std::memcpy(pre_mapped, pre_verts, sizeof(pre_verts));
  fex_vkUnmapMemory(dev, pre_mem);
  mock.decoded.clear();
  CHECK(fex_vkBindBufferMemory(dev, pre_buf, pre_mem, 0) == VK_SUCCESS);
  CHECK(fex_vkQueueSubmit(queue, 1, &submit_info, nullptr) == VK_SUCCESS);
  bool saw_post_bind_upload = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING && c.w0 == pre_buf_id) {
      saw_post_bind_upload = true;
    }
  }
  CHECK(saw_post_bind_upload);
  fex_vkDestroyBuffer(dev, pre_buf, nullptr);
  fex_vkFreeMemory(dev, pre_mem, nullptr);

  // Wave 2: 0x121 copyBuffer, 0x122 copyImage, 0x123 setVertexLayout, offscreen RP, dynamic offset
  mock.decoded.clear();
  VkFramebufferCreateInfo off_fbci{0, nullptr, 0, rp, 1, &tex_view, 64, 64, 1};
  VkFramebuffer off_fb = nullptr;
  CHECK(fex_vkCreateFramebuffer(dev, &off_fbci, nullptr, &off_fb) == VK_SUCCESS && off_fb != nullptr);
  VkCommandBuffer w2_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w2_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w2_cmd, &cbbi) == VK_SUCCESS);
  VkBufferCopy buf_copy{0, 16, 32};
  fex_vkCmdCopyBuffer(w2_cmd, buf, buf, 1, &buf_copy);
  VkImageCopy img_copy{{1, 0, 0, 1}, {0, 0, 0}, {1, 0, 0, 1}, {4, 4, 0}, {32, 32, 1}};
  fex_vkCmdCopyImage(w2_cmd, tex_img, 0, tex_img, 0, 1, &img_copy);
  VkRenderPassBeginInfo off_rpbi{0, nullptr, rp, off_fb, {{0, 0}, {64, 64}}, 1, &clear_val};
  fex_vkCmdBeginRenderPass(w2_cmd, &off_rpbi, 0);
  uint32_t dyn_off = 256u;
  fex_vkCmdBindDescriptorSets(w2_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 1, &dyn_off);
  fex_vkCmdEndRenderPass(w2_cmd);
  CHECK(fex_vkEndCommandBuffer(w2_cmd) == VK_SUCCESS);
  VkSubmitInfo w2_sub{0, nullptr, 0, nullptr, nullptr, 1, &w2_cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &w2_sub, nullptr) == VK_SUCCESS);
  bool saw_copy_buf = false, saw_copy_img = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_COPY_BUFFER) saw_copy_buf = true;
    if (c.type == FEX_GPU_VK_CMD_COPY_IMAGE) saw_copy_img = true;
  }
  CHECK(saw_copy_buf && saw_copy_img);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdCopyImage") != nullptr);
  fex_vkDestroyFramebuffer(dev, off_fb, nullptr);

  // Wave 3: loadOp=LOAD -> 0x10D flag 2u, STORAGE_BUFFER/_DYNAMIC -> 0x10A flag 4u,
  // CreateImage mipLevels+samples -> 0x106 hdr.flags, STORAGE_BUFFER_BIT in CreateBuffer.
  mock.decoded.clear();
  VkAttachmentDescription load_att{0, 44, 1, VK_ATTACHMENT_LOAD_OP_LOAD, 0, 2, 2, 0, 1};
  VkRenderPassCreateInfo load_rpci{0, nullptr, 0, 1, &load_att, 0, nullptr, 0, nullptr};
  VkRenderPass load_rp = nullptr;
  CHECK(fex_vkCreateRenderPass(dev, &load_rpci, nullptr, &load_rp) == VK_SUCCESS && load_rp != nullptr);

  VkCommandBuffer w3_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w3_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w3_cmd, &cbbi) == VK_SUCCESS);
  VkRenderPassBeginInfo load_rpbi{0, nullptr, load_rp, fb, {{0, 0}, {64, 64}}, 0, nullptr};
  fex_vkCmdBeginRenderPass(w3_cmd, &load_rpbi, 0);
  fex_vkCmdEndRenderPass(w3_cmd);
  CHECK(fex_vkEndCommandBuffer(w3_cmd) == VK_SUCCESS);
  VkSubmitInfo w3_sub{0, nullptr, 0, nullptr, nullptr, 1, &w3_cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &w3_sub, nullptr) == VK_SUCCESS);

  VkBuffer storage_buf = nullptr;
  VkBufferCreateInfo sbuf_ci{0, nullptr, 0, 128,
                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             0, 0, nullptr};
  CHECK(fex_vkCreateBuffer(dev, &sbuf_ci, nullptr, &storage_buf) == VK_SUCCESS && storage_buf != nullptr);

  VkDescriptorBufferInfo sb_info{storage_buf, 0, 128};
  VkWriteDescriptorSet sb_writes[2]{};
  sb_writes[0].dstSet = dset;
  sb_writes[0].dstBinding = 2;
  sb_writes[0].descriptorCount = 1;
  sb_writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  sb_writes[0].pBufferInfo = &sb_info;
  sb_writes[1].dstSet = dset;
  sb_writes[1].dstBinding = 3;
  sb_writes[1].descriptorCount = 1;
  sb_writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  sb_writes[1].pBufferInfo = &sb_info;
  fex_vkUpdateDescriptorSets(dev, 2, sb_writes, 0, nullptr);

  VkImage mip_img = nullptr;
  VkImageCreateInfo mip_ci{0, nullptr, 0, 1, 44, {32, 32, 1}, 4, 1, 2, 0, 0x10u, 0, 0, nullptr, 0};
  CHECK(fex_vkCreateImage(dev, &mip_ci, nullptr, &mip_img) == VK_SUCCESS && mip_img != nullptr);
  CHECK(fex_vkQueueSubmit(queue, 0, nullptr, nullptr) == VK_SUCCESS);

  bool saw_load_color = false;
  uint32_t storage_bg_count = 0;
  bool saw_mip_samples_flags = false;
  bool saw_storage_buf_create = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_BEGIN_RENDER_PASS &&
        (c.flags & FEX_GPU_VK_RENDER_PASS_FLAG_LOAD_COLOR) != 0u) {
      saw_load_color = true;
    }
    if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP &&
        (c.flags & FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_BUFFER) != 0u) {
      ++storage_bg_count;
    }
    if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE &&
        (c.flags & 0xFFu) == 4u && ((c.flags >> 8) & 0xFFu) == 2u) {
      saw_mip_samples_flags = true;
    }
    if (c.type == FEX_GPU_VK_CMD_CREATE_BUFFER && c.w0 != 0u) {
      saw_storage_buf_create = true;
    }
  }
  CHECK(saw_load_color);
  CHECK(storage_bg_count == 2u);
  CHECK(saw_mip_samples_flags);
  CHECK(saw_storage_buf_create);
  fex_vkDestroyImage(dev, mip_img, nullptr);
  fex_vkDestroyBuffer(dev, storage_buf, nullptr);
  fex_vkDestroyRenderPass(dev, load_rp, nullptr);

  // Wave 4: Multi-Set 0..3, 0x124 BlitImage, 0x125 MRT + dynamic rendering, vkcube entrypoints.
  mock.decoded.clear();
  VkDescriptorSetLayout set_layouts[4] = {dsl, dsl, dsl, dsl};
  VkPipelineLayoutCreateInfo pl4_ci{0, nullptr, 0, 4, set_layouts, 0, nullptr};
  VkPipelineLayout pl4 = nullptr;
  CHECK(fex_vkCreatePipelineLayout(dev, &pl4_ci, nullptr, &pl4) == VK_SUCCESS && pl4 != nullptr);
  VkDescriptorSet sets4[4] = {dset, dset, dset, dset};

  VkImage mrt_c0 = nullptr, mrt_c1 = nullptr, mrt_depth = nullptr;
  VkImageCreateInfo color_ci{0, nullptr, 0, 1, 44, {64, 64, 1}, 1, 1, 1, 0, 0x10u, 0, 0, nullptr, 0};
  VkImageCreateInfo depth_ci{0, nullptr, 0, 1, 126, {64, 64, 1}, 1, 1, 1, 0, 0x20u, 0, 0, nullptr, 0};
  CHECK(fex_vkCreateImage(dev, &color_ci, nullptr, &mrt_c0) == VK_SUCCESS);
  CHECK(fex_vkCreateImage(dev, &color_ci, nullptr, &mrt_c1) == VK_SUCCESS);
  CHECK(fex_vkCreateImage(dev, &depth_ci, nullptr, &mrt_depth) == VK_SUCCESS);

  VkImageView mrt_v0 = nullptr, mrt_v1 = nullptr, mrt_vd = nullptr;
  VkImageViewCreateInfo v_c0{0, nullptr, 0, mrt_c0, 1, 44, {0, 0, 0, 0}, {0x1u, 0, 1, 0, 1}};
  VkImageViewCreateInfo v_c1{0, nullptr, 0, mrt_c1, 1, 44, {0, 0, 0, 0}, {0x1u, 0, 1, 0, 1}};
  VkImageViewCreateInfo v_dp{0, nullptr, 0, mrt_depth, 1, 126, {0, 0, 0, 0}, {0x2u, 0, 1, 0, 1}};
  CHECK(fex_vkCreateImageView(dev, &v_c0, nullptr, &mrt_v0) == VK_SUCCESS);
  CHECK(fex_vkCreateImageView(dev, &v_c1, nullptr, &mrt_v1) == VK_SUCCESS);
  CHECK(fex_vkCreateImageView(dev, &v_dp, nullptr, &mrt_vd) == VK_SUCCESS);

  VkImageView mrt_atts[3] = {mrt_v0, mrt_v1, mrt_vd};
  VkFramebufferCreateInfo mrt_fbci{0, nullptr, 0, rp, 3, mrt_atts, 64, 64, 1};
  VkFramebuffer mrt_fb = nullptr;
  CHECK(fex_vkCreateFramebuffer(dev, &mrt_fbci, nullptr, &mrt_fb) == VK_SUCCESS);

  VkAttachmentDescription load_att4{0, 44, 1, VK_ATTACHMENT_LOAD_OP_LOAD, 0, 2, 2, 0, 1};
  VkRenderPassCreateInfo load_rpci4{0, nullptr, 0, 1, &load_att4, 0, nullptr, 0, nullptr};
  VkRenderPass load_rp4 = nullptr;
  CHECK(fex_vkCreateRenderPass(dev, &load_rpci4, nullptr, &load_rp4) == VK_SUCCESS);

  VkCommandBuffer w4_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w4_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w4_cmd, &cbbi) == VK_SUCCESS);

  VkRenderPassBeginInfo mrt_rpbi{0, nullptr, load_rp4, mrt_fb, {{0, 0}, {64, 64}}, 1, &clear_val};
  fex_vkCmdBeginRenderPass(w4_cmd, &mrt_rpbi, 0);
  fex_vkCmdBindDescriptorSets(w4_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl4, 0, 4, sets4, 0, nullptr);
  fex_vkCmdEndRenderPass(w4_cmd);

  VkImageBlit blit_reg{{0x1u, 0, 0, 1}, {{0, 0, 0}, {32, 32, 1}},
                       {0x1u, 0, 0, 1}, {{0, 0, 0}, {64, 64, 1}}};
  fex_vkCmdBlitImage(w4_cmd, mrt_c0, 0, mrt_c1, 0, 1, &blit_reg, 1u);

  VkRenderingAttachmentInfo dyn_colors[2]{};
  dyn_colors[0].imageView = mrt_v0;
  dyn_colors[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  dyn_colors[1].imageView = mrt_v1;
  dyn_colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  VkRenderingAttachmentInfo dyn_depth{};
  dyn_depth.imageView = mrt_vd;
  VkRenderingInfo dyn_ri{0, nullptr, 0, {{0, 0}, {64, 64}}, 1, 0, 2, dyn_colors, &dyn_depth, nullptr};
  fex_vkCmdBeginRendering(w4_cmd, &dyn_ri);
  fex_vkCmdEndRendering(w4_cmd);

  CHECK(fex_vkEndCommandBuffer(w4_cmd) == VK_SUCCESS);
  VkSubmitInfo w4_sub{0, nullptr, 0, nullptr, nullptr, 1, &w4_cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &w4_sub, nullptr) == VK_SUCCESS);

  uint32_t seen_sets_mask = 0u;
  bool saw_blit_linear = false;
  uint32_t mrt_rp_count = 0u;
  bool saw_mrt_load_depth = false;
  bool saw_dyn_rendering = false;
  uint32_t end_rp_count = 0u;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_BIND_BIND_GROUP && c.w1 < 4u) {
      seen_sets_mask |= (1u << c.w1);
    }
    if (c.type == FEX_GPU_VK_CMD_BLIT_IMAGE &&
        (c.flags & FEX_GPU_VK_BLIT_FILTER_LINEAR) != 0u) {
      saw_blit_linear = true;
    }
    if (c.type == FEX_GPU_VK_CMD_BEGIN_RENDER_PASS_MRT && c.w0 == 2u) {
      ++mrt_rp_count;
      if (c.flags == (FEX_GPU_VK_RENDER_PASS_MRT_FLAG_LOAD_COLOR |
                      FEX_GPU_VK_RENDER_PASS_MRT_FLAG_HAS_DEPTH)) {
        saw_mrt_load_depth = true;
      }
    }
    if (c.type == FEX_GPU_VK_CMD_BEGIN_RENDERING && c.w0 == 2u &&
        (c.flags & 2u) != 0u) {
      saw_dyn_rendering = true;
    }
    if (c.type == FEX_GPU_VK_CMD_END_RENDER_PASS) {
      ++end_rp_count;
    }
  }
  CHECK(seen_sets_mask == 0xFu);
  CHECK(saw_blit_linear);
  CHECK(mrt_rp_count == 1u);
  CHECK(saw_mrt_load_depth);
  CHECK(saw_dyn_rendering);
  CHECK(end_rp_count == 2u);

  const char* vkcube_inst_procs[] = {
      "vkEnumerateInstanceExtensionProperties",
      "vkCreateWaylandSurfaceKHR",
      "vkGetPhysicalDeviceWaylandPresentationSupportKHR",
      "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
      "vkGetPhysicalDeviceSurfaceFormatsKHR",
      "vkGetPhysicalDeviceSurfacePresentModesKHR",
  };
  for (const char* p : vkcube_inst_procs) {
    CHECK(fex_vkGetInstanceProcAddr(inst, p) != nullptr);
  }
  const char* vkcube_dev_procs[] = {
      "vkCreateSwapchainKHR",     "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR",
      "vkQueuePresentKHR",        "vkCreateImageView",       "vkCreateSampler",
      "vkCmdCopyBufferToImage",   "vkCmdPipelineBarrier",    "vkCreateFence",
      "vkCreateSemaphore",        "vkWaitForFences",         "vkResetFences",
      "vkCmdBlitImage",           "vkCmdBeginRendering",     "vkCmdBeginRenderingKHR",
      "vkCmdEndRendering",        "vkCmdEndRenderingKHR",
  };
  for (const char* p : vkcube_dev_procs) {
    CHECK(fex_vkGetDeviceProcAddr(dev, p) != nullptr);
  }

  // Wave 5: separate sampler/sampled-image/storage-image, indirect draw/dispatch,
  // blend constants, stencil ref, and timeline semaphores.
  mock.decoded.clear();
  VkBuffer ind_buf = nullptr;
  VkBufferCreateInfo ind_ci{0, nullptr, 0, 256, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, 0, 0, nullptr};
  CHECK(fex_vkCreateBuffer(dev, &ind_ci, nullptr, &ind_buf) == VK_SUCCESS && ind_buf != nullptr);

  VkImage stor_img = nullptr;
  VkImageCreateInfo stor_ci{0, nullptr, 0, 1, 37, {32, 32, 1}, 1, 1, 1, 0,
                            VK_IMAGE_USAGE_STORAGE_BIT, 0, 0, nullptr, 0};
  CHECK(fex_vkCreateImage(dev, &stor_ci, nullptr, &stor_img) == VK_SUCCESS && stor_img != nullptr);
  VkImageView stor_view = nullptr;
  VkImageViewCreateInfo stor_vci{0, nullptr, 0, stor_img, 1, 37, {0, 0, 0, 0}, {0x1u, 0, 1, 0, 1}};
  CHECK(fex_vkCreateImageView(dev, &stor_vci, nullptr, &stor_view) == VK_SUCCESS);

  VkDescriptorImageInfo sep_smp{smp, nullptr, 0};
  VkDescriptorImageInfo sep_tex{nullptr, tex_view, 0};
  VkDescriptorImageInfo sep_stor{nullptr, stor_view, 0};
  VkWriteDescriptorSet sep_writes[3]{};
  sep_writes[0].dstSet = dset;
  sep_writes[0].dstBinding = 0;
  sep_writes[0].descriptorCount = 1;
  sep_writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
  sep_writes[0].pImageInfo = &sep_smp;
  sep_writes[1].dstSet = dset;
  sep_writes[1].dstBinding = 1;
  sep_writes[1].descriptorCount = 1;
  sep_writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  sep_writes[1].pImageInfo = &sep_tex;
  sep_writes[2].dstSet = dset;
  sep_writes[2].dstBinding = 2;
  sep_writes[2].descriptorCount = 1;
  sep_writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  sep_writes[2].pImageInfo = &sep_stor;
  fex_vkUpdateDescriptorSets(dev, 3, sep_writes, 0, nullptr);

  VkCommandBuffer w5_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w5_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w5_cmd, &cbbi) == VK_SUCCESS);
  const float blend_c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  fex_vkCmdSetBlendConstants(w5_cmd, blend_c);
  fex_vkCmdSetStencilReference(w5_cmd, 3u, 0x5Au);
  fex_vkCmdDrawIndirect(w5_cmd, ind_buf, 0, 2, 16);
  fex_vkCmdDrawIndexedIndirect(w5_cmd, ind_buf, 64, 3, 20);
  fex_vkCmdDispatchIndirect(w5_cmd, ind_buf, 128);
  CHECK(fex_vkEndCommandBuffer(w5_cmd) == VK_SUCCESS);

  VkSemaphoreTypeCreateInfo tl_type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr,
                                    VK_SEMAPHORE_TYPE_TIMELINE, 5ull};
  VkSemaphoreCreateInfo tl_ci{0, &tl_type, 0};
  VkSemaphore tl_sem = nullptr;
  CHECK(fex_vkCreateSemaphore(dev, &tl_ci, nullptr, &tl_sem) == VK_SUCCESS && tl_sem != nullptr);
  uint64_t tl_val = 0;
  CHECK(fex_vkGetSemaphoreCounterValue(dev, tl_sem, &tl_val) == VK_SUCCESS && tl_val == 5ull);

  uint64_t wait_v = 5ull, sig_v = 10ull;
  VkTimelineSemaphoreSubmitInfo tl_sub{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr,
                                       1, &wait_v, 1, &sig_v};
  uint32_t wait_stage = 0;
  VkSubmitInfo w5_sub{0, &tl_sub, 1, &tl_sem, &wait_stage, 1, &w5_cmd, 1, &tl_sem};
  CHECK(fex_vkQueueSubmit(queue, 1, &w5_sub, nullptr) == VK_SUCCESS);
  CHECK(fex_vkGetSemaphoreCounterValue(dev, tl_sem, &tl_val) == VK_SUCCESS && tl_val == 10ull);

  VkSemaphoreSignalInfo sig_info{0, nullptr, tl_sem, 15ull};
  CHECK(fex_vkSignalSemaphore(dev, &sig_info) == VK_SUCCESS);
  uint64_t wait_target = 15ull;
  VkSemaphoreWaitInfo wait_info{0, nullptr, 0, 1, &tl_sem, &wait_target};
  CHECK(fex_vkWaitSemaphores(dev, &wait_info, 1000000ull) == VK_SUCCESS);

  uint64_t timeout_target = 99ull;
  VkSemaphoreWaitInfo to_info{0, nullptr, 0, 1, &tl_sem, &timeout_target};
  CHECK(fex_vkWaitSemaphores(dev, &to_info, 1000ull) == VK_TIMEOUT);

  bool saw_smp_only = false, saw_tex_only = false, saw_stor_img = false;
  bool saw_draw_ind = false, saw_draw_idx_ind = false, saw_disp_ind = false;
  bool saw_blend = false, saw_stencil = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP) {
      if (c.flags & FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLER_ONLY) saw_smp_only = true;
      if (c.flags & FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLED_IMAGE_ONLY) saw_tex_only = true;
      if (c.flags & FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_IMAGE) saw_stor_img = true;
    }
    if (c.type == FEX_GPU_VK_CMD_DRAW_INDIRECT) saw_draw_ind = true;
    if (c.type == FEX_GPU_VK_CMD_DRAW_INDEXED_INDIRECT) saw_draw_idx_ind = true;
    if (c.type == FEX_GPU_VK_CMD_DISPATCH_INDIRECT) saw_disp_ind = true;
    if (c.type == FEX_GPU_VK_CMD_SET_BLEND_CONSTANTS) saw_blend = true;
    if (c.type == FEX_GPU_VK_CMD_SET_STENCIL_REFERENCE && c.w0 == 3u && c.w1 == 0x5Au) saw_stencil = true;
  }
  CHECK(saw_smp_only && saw_tex_only && saw_stor_img);
  CHECK(saw_draw_ind && saw_draw_idx_ind && saw_disp_ind && saw_blend && saw_stencil);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkWaitSemaphoresKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdDrawIndirect") != nullptr);

  fex_vkDestroySemaphore(dev, tl_sem, nullptr);
  fex_vkDestroyImageView(dev, stor_view, nullptr);
  fex_vkDestroyImage(dev, stor_img, nullptr);
  fex_vkDestroyBuffer(dev, ind_buf, nullptr);

  // Wave 6: 0x12B CreateImageExt, 0x12C CreateImageViewExt, 0x12D ExtendedDynamicState,
  // Features2/Properties2/FormatProperties2.
  mock.decoded.clear();
  VkImage cube_img = nullptr;
  VkImageCreateInfo cube_ci{0, nullptr, 0x10u /* CUBE_COMPATIBLE */, 1, 37, {64, 64, 1},
                            4, 6, 1, 0, 0x10u, 0, 0, nullptr, 0};
  CHECK(fex_vkCreateImage(dev, &cube_ci, nullptr, &cube_img) == VK_SUCCESS && cube_img != nullptr);
  VkImageView cube_view = nullptr;
  VkImageViewCreateInfo cube_vci{0, nullptr, 0, cube_img, 3u /* CUBE */, 37,
                                 {0, 0, 0, 0}, {0x1u, 1, 3, 0, 6}};
  CHECK(fex_vkCreateImageView(dev, &cube_vci, nullptr, &cube_view) == VK_SUCCESS && cube_view != nullptr);

  VkCommandBuffer w6_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w6_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w6_cmd, &cbbi) == VK_SUCCESS);
  fex_vkCmdSetCullMode(w6_cmd, VK_CULL_MODE_BACK_BIT);
  fex_vkCmdSetFrontFace(w6_cmd, VK_FRONT_FACE_CLOCKWISE);
  fex_vkCmdSetPrimitiveTopology(w6_cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
  fex_vkCmdSetDepthTestEnable(w6_cmd, VK_TRUE);
  fex_vkCmdSetDepthWriteEnable(w6_cmd, VK_TRUE);
  fex_vkCmdSetDepthCompareOp(w6_cmd, 1u);
  fex_vkCmdSetStencilTestEnable(w6_cmd, VK_FALSE);
  CHECK(fex_vkEndCommandBuffer(w6_cmd) == VK_SUCCESS);
  VkSubmitInfo w6_sub{0, nullptr, 0, nullptr, nullptr, 1, &w6_cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &w6_sub, nullptr) == VK_SUCCESS);

  bool saw_img_ext = false, saw_view_ext = false;
  uint32_t eds_mask = 0u;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_EXT && (c.flags & 1u) != 0u) saw_img_ext = true;
    if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT) saw_view_ext = true;
    if (c.type == FEX_GPU_VK_CMD_SET_EXTENDED_DYNAMIC_STATE && c.w0 < 7u) {
      eds_mask |= (1u << c.w0);
    }
  }
  CHECK(saw_img_ext && saw_view_ext && eds_mask == 0x7Fu);

  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, nullptr, {}};
  VkPhysicalDeviceDynamicRenderingFeatures dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, &f12, 0};
  VkPhysicalDeviceTimelineSemaphoreFeatures ts{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, &dr, 0};
  VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, &ts, 0};
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &eds, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2);
  CHECK(f12.fields[9] == VK_TRUE && f12.fields[31] == VK_TRUE &&
        f12.fields[37] == VK_TRUE && f12.fields[38] == VK_TRUE &&
        dr.dynamicRendering == VK_TRUE &&
        ts.timelineSemaphore == VK_TRUE && eds.extendedDynamicState == VK_TRUE);

  VkFormatProperties2 fp2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, nullptr, {}};
  fex_vkGetPhysicalDeviceFormatProperties2(phys, 126u /* D32_SFLOAT */, &fp2);
  CHECK((fp2.formatProperties.optimalTilingFeatures & 0x200u) != 0u);
  CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceFeatures2KHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdSetCullModeEXT") != nullptr);

  fex_vkDestroyImageView(dev, cube_view, nullptr);
  fex_vkDestroyImage(dev, cube_img, nullptr);

  // Wave 7: CopyBufferToImage (arrayLayer=1, mipLevel=1, BC7 compressed flags=1),
  // DescriptorUpdateTemplate, and CopyCommands2.
  mock.decoded.clear();
  VkImage bc7_img = nullptr;
  VkImageCreateInfo bc7_ci{0, nullptr, 0, 1, 145u /* BC7_UNORM */, {16, 16, 1},
                           2, 2, 1, 0, 0x10u, 0, 0, nullptr, 0};
  CHECK(fex_vkCreateImage(dev, &bc7_ci, nullptr, &bc7_img) == VK_SUCCESS && bc7_img != nullptr);

  VkDescriptorUpdateTemplateEntry tmpl_entries[2]{
      {0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, sizeof(VkDescriptorBufferInfo)},
      {1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sizeof(VkDescriptorBufferInfo),
       sizeof(VkDescriptorImageInfo)},
  };
  VkDescriptorUpdateTemplateCreateInfo tmpl_ci{0, nullptr, 0, 2, tmpl_entries, 0, dsl, 0, playout, 0};
  VkDescriptorUpdateTemplate tmpl = nullptr;
  CHECK(fex_vkCreateDescriptorUpdateTemplate(dev, &tmpl_ci, nullptr, &tmpl) == VK_SUCCESS &&
        tmpl != nullptr);
  struct TemplateData {
    VkDescriptorBufferInfo buf;
    VkDescriptorImageInfo img;
  } tdata{{buf, 0, 64}, {nullptr, tex_view, 0}};
  fex_vkUpdateDescriptorSetWithTemplate(dev, dset, tmpl, &tdata);

  VkCommandBuffer w7_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w7_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w7_cmd, &cbbi) == VK_SUCCESS);
  VkBufferImageCopy bc7_copy{0, 0, 0, {0x1u, 1, 1, 1}, {0, 0, 0}, {8, 8, 1}};
  fex_vkCmdCopyBufferToImage(w7_cmd, buf, bc7_img, 0, 1, &bc7_copy);

  VkBufferImageCopy2 c2_reg{0, nullptr, 0, 0, 0, {0x1u, 0, 0, 1}, {0, 0, 0}, {4, 4, 1}};
  VkCopyBufferToImageInfo2 c2_info{0, nullptr, buf, bc7_img, 0, 1, &c2_reg};
  fex_vkCmdCopyBufferToImage2(w7_cmd, &c2_info);

  VkBufferCopy2 b2_reg{0, nullptr, 0, 16, 32};
  VkCopyBufferInfo2 b2_info{0, nullptr, buf, buf, 1, &b2_reg};
  fex_vkCmdCopyBuffer2(w7_cmd, &b2_info);

  VkImageBlit2 bl2_reg{0, nullptr, {0x1u, 0, 0, 1}, {{0, 0, 0}, {8, 8, 1}},
                       {0x1u, 0, 0, 1}, {{0, 0, 0}, {16, 16, 1}}};
  VkBlitImageInfo2 bl2_info{0, nullptr, tex_img, 0, bc7_img, 0, 1, &bl2_reg, 1u};
  fex_vkCmdBlitImage2(w7_cmd, &bl2_info);
  CHECK(fex_vkEndCommandBuffer(w7_cmd) == VK_SUCCESS);

  VkSubmitInfo w7_sub{0, nullptr, 0, nullptr, nullptr, 1, &w7_cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &w7_sub, nullptr) == VK_SUCCESS);

  uint32_t bc7_copy_count = 0u;
  bool saw_copy_buf2 = false, saw_blit2 = false, saw_tmpl_sampled = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_COPY_BUFFER_TO_IMAGE &&
        (c.flags & FEX_GPU_VK_COPY_FLAG_BLOCK_COMPRESSED) != 0u) {
      ++bc7_copy_count;
    }
    if (c.type == FEX_GPU_VK_CMD_COPY_BUFFER) saw_copy_buf2 = true;
    if (c.type == FEX_GPU_VK_CMD_BLIT_IMAGE && (c.flags & FEX_GPU_VK_BLIT_FILTER_LINEAR) != 0u) {
      saw_blit2 = true;
    }
    if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP &&
        (c.flags & FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLED_IMAGE_ONLY) != 0u) {
      saw_tmpl_sampled = true;
    }
  }
  CHECK(bc7_copy_count == 2u && saw_copy_buf2 && saw_blit2 && saw_tmpl_sampled);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkUpdateDescriptorSetWithTemplateKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdCopyBufferToImage2KHR") != nullptr);

  fex_vkDestroyDescriptorUpdateTemplate(dev, tmpl, nullptr);
  fex_vkDestroyImage(dev, bc7_img, nullptr);

  // Wave 8: 0x12E..0x134, sync2, renderpass2, query pool results, features2/properties2.
  mock.decoded.clear();
  VkAttachmentDescription2 rp2_att{0, nullptr, 0, 44, 1, VK_ATTACHMENT_LOAD_OP_LOAD, 0, 2, 2, 0, 1};
  VkRenderPassCreateInfo2 rp2_ci{0, nullptr, 0, 1, &rp2_att, 0, nullptr, 0, nullptr, 0, nullptr};
  VkRenderPass rp2 = nullptr;
  CHECK(fex_vkCreateRenderPass2(dev, &rp2_ci, nullptr, &rp2) == VK_SUCCESS && rp2 != nullptr);

  VkQueryPoolCreateInfo qp_ci{0, nullptr, 0, 1u /* TIMESTAMP */, 4u, 0};
  VkQueryPool qp = nullptr;
  CHECK(fex_vkCreateQueryPool(dev, &qp_ci, nullptr, &qp) == VK_SUCCESS && qp != nullptr);

  VkCommandBuffer w8_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w8_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w8_cmd, &cbbi) == VK_SUCCESS);

  VkSubpassBeginInfo sub_begin_info{0, nullptr, 0};
  VkSubpassEndInfo se_info{0, nullptr};
  VkRenderPassBeginInfo rp2_bi{0, nullptr, rp2, fb, {{0, 0}, {64, 64}}, 1, &clear_val};
  fex_vkCmdBeginRenderPass2(w8_cmd, &rp2_bi, &sub_begin_info);
  VkClearAttachment clr_att{0x1u, 0u, clear_val};
  VkClearRect clr_rect{{{0, 0}, {32, 32}}, 0u, 1u};
  fex_vkCmdClearAttachments(w8_cmd, 1u, &clr_att, 1u, &clr_rect);
  fex_vkCmdSetDepthBias(w8_cmd, 1.0f, 0.0f, 1.5f);
  fex_vkCmdNextSubpass2(w8_cmd, &sub_begin_info, &se_info);
  fex_vkCmdEndRenderPass2(w8_cmd, &se_info);

  VkClearColorValue cc_val{{0.1f, 0.2f, 0.3f, 0.4f}};
  VkImageSubresourceRange clr_range{0x1u, 0u, 1u, 0u, 2u};
  fex_vkCmdClearColorImage(w8_cmd, tex_img, 0u, &cc_val, 1u, &clr_range);
  VkClearDepthStencilValue ds_val{1.0f, 0u};
  VkImageSubresourceRange ds_range{0x2u, 0u, 1u, 0u, 1u};
  fex_vkCmdClearDepthStencilImage(w8_cmd, tex_img, 0u, &ds_val, 1u, &ds_range);

  VkBufferImageCopy2 img2buf_reg{0, nullptr, 0, 0, 0, {0x1u, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
  VkCopyImageToBufferInfo2 img2buf_info{0, nullptr, tex_img, 0, buf, 1, &img2buf_reg};
  fex_vkCmdCopyImageToBuffer2(w8_cmd, &img2buf_info);

  VkImageResolve2 res_reg{0, nullptr, {0x1u, 0, 1, 1}, {0, 0, 0},
                           {0x1u, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
  VkResolveImageInfo2 res_info{0, nullptr, tex_img, 0, tex_img, 0, 1, &res_reg};
  fex_vkCmdResolveImage2(w8_cmd, &res_info);

  fex_vkCmdResetQueryPool(w8_cmd, qp, 0, 4);
  fex_vkCmdBeginQuery(w8_cmd, qp, 0, 0);
  fex_vkCmdEndQuery(w8_cmd, qp, 0);
  fex_vkCmdWriteTimestamp2(w8_cmd, 1ull, qp, 1);

  VkDependencyInfo dep_info{};
  fex_vkCmdPipelineBarrier2(w8_cmd, &dep_info);
  CHECK(fex_vkEndCommandBuffer(w8_cmd) == VK_SUCCESS);

  VkCommandBufferSubmitInfo cb_sub{0, nullptr, w8_cmd, 0};
  VkSubmitInfo2 sub2{0, nullptr, 0, 0, nullptr, 1, &cb_sub, 0, nullptr};
  CHECK(fex_vkQueueSubmit2(queue, 1, &sub2, nullptr) == VK_SUCCESS);

  uint64_t qres[4]{};
  CHECK(fex_vkGetQueryPoolResults(dev, qp, 0, 2, sizeof(qres), qres, sizeof(uint64_t) * 2u,
                                  0x1u /* 64_BIT */ | 0x2u /* WAIT */ | 0x4u /* WITH_AVAIL */) ==
        VK_SUCCESS);
  CHECK(qres[0] > 0ull && qres[1] == 1ull && qres[2] > qres[0] && qres[3] == 1ull);

  bool saw_i2b = false, saw_cci = false, saw_cdsi = false, saw_ca = false, saw_res = false,
       saw_db = false, saw_qop = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_COPY_IMAGE_TO_BUFFER) saw_i2b = true;
    if (c.type == FEX_GPU_VK_CMD_CLEAR_COLOR_IMAGE && c.flags == 2u) saw_cci = true;
    if (c.type == FEX_GPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE) saw_cdsi = true;
    if (c.type == FEX_GPU_VK_CMD_CLEAR_ATTACHMENTS) saw_ca = true;
    if (c.type == FEX_GPU_VK_CMD_RESOLVE_IMAGE) saw_res = true;
    if (c.type == FEX_GPU_VK_CMD_SET_DEPTH_BIAS) saw_db = true;
    if (c.type == FEX_GPU_VK_CMD_QUERY_OP) saw_qop = true;
  }
  CHECK(saw_i2b && saw_cci && saw_cdsi && saw_ca && saw_res && saw_db && saw_qop);

  VkPhysicalDeviceSynchronization2Features sync2_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, nullptr, 0};
  VkPhysicalDeviceRobustness2FeaturesEXT r2_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &sync2_f, 0, 0, 0};
  VkPhysicalDeviceFeatures2 f2_w8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &r2_f, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w8);
  CHECK(sync2_f.synchronization2 == VK_TRUE && r2_f.nullDescriptor == VK_TRUE);

  VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT vad_p{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT, nullptr, 0};
  VkPhysicalDeviceProperties2 p2_w8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &vad_p, {}};
  fex_vkGetPhysicalDeviceProperties2(phys, &p2_w8);
  CHECK(vad_p.maxVertexAttribDivisor > 0u);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkQueueSubmit2KHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkGetQueryPoolResults") != nullptr);

  fex_vkDestroyQueryPool(dev, qp, nullptr);
  fex_vkDestroyRenderPass(dev, rp2, nullptr);

  // Wave 9: Vulkan 1.1/1.2 Properties2/Features2 pNext, *MemoryRequirements2, Bind*Memory2,
  // GetDescriptorSetLayoutSupport, TrimCommandPool.
  VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES,
                                         nullptr, {}, {}, {}, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  VkPhysicalDeviceVulkan12Properties p12{};
  p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  p12.pNext = &p11;
  VkPhysicalDeviceDriverProperties drv_p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &p12,
                                         0, {}, {}, {}};
  VkPhysicalDeviceIDProperties id_p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, &drv_p,
                                    {}, {}, {}, 0, 0};
  VkPhysicalDeviceMaintenance3Properties m3_p{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, &id_p, 0, 0};
  VkPhysicalDeviceProperties2 p2_w9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &m3_p, {}};
  fex_vkGetPhysicalDeviceProperties2(phys, &p2_w9);
  CHECK(p11.subgroupSize == 32u && p12.maxTimelineSemaphoreValueDifference > 0ull);
  CHECK(drv_p.driverID == 1u && id_p.deviceNodeMask == 1u && m3_p.maxPerSetDescriptors == 1024u);

  VkPhysicalDeviceTransformFeedbackFeaturesEXT tf_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, nullptr, VK_TRUE, VK_TRUE};
  VkPhysicalDeviceScalarBlockLayoutFeatures sbl_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, &tf_f, 0};
  VkPhysicalDeviceHostQueryResetFeatures hqr_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, &sbl_f, 0};
  VkPhysicalDeviceFeatures2 f2_w9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &hqr_f, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w9);
  CHECK(tf_f.transformFeedback == VK_TRUE && tf_f.geometryStreams == VK_TRUE);
  CHECK(sbl_f.scalarBlockLayout == VK_TRUE && hqr_f.hostQueryReset == VK_TRUE);

  VkPhysicalDeviceMemoryProperties2 mp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
                                        nullptr, {}};
  fex_vkGetPhysicalDeviceMemoryProperties2(phys, &mp2);
  CHECK(mp2.memoryProperties.memoryTypeCount > 0u);

  uint32_t qf2_count = 0u;
  fex_vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qf2_count, nullptr);
  CHECK(qf2_count > 0u);
  std::vector<VkQueueFamilyProperties2> qf2(qf2_count);
  fex_vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qf2_count, qf2.data());
  CHECK(qf2[0].queueFamilyProperties.queueCount > 0u);

  VkPhysicalDeviceImageFormatInfo2 if_info{0, nullptr, 37u, 1u, 0u, 0x10u, 0u};
  VkImageFormatProperties2 if_props{0, nullptr, {}};
  CHECK(fex_vkGetPhysicalDeviceImageFormatProperties2(phys, &if_info, &if_props) == VK_SUCCESS);
  CHECK(if_props.imageFormatProperties.maxExtent.width >= 8192u);

  VkBufferMemoryRequirementsInfo2 bmr_info{0, nullptr, buf};
  VkMemoryRequirements2 bmr_out{0, nullptr, {}};
  fex_vkGetBufferMemoryRequirements2(dev, &bmr_info, &bmr_out);
  CHECK(bmr_out.memoryRequirements.size > 0ull);

  VkImageMemoryRequirementsInfo2 imr_info{0, nullptr, tex_img};
  VkMemoryRequirements2 imr_out{0, nullptr, {}};
  fex_vkGetImageMemoryRequirements2(dev, &imr_info, &imr_out);
  CHECK(imr_out.memoryRequirements.size > 0ull);

  VkBindBufferMemoryInfo bb2{0, nullptr, buf, mem, 0};
  CHECK(fex_vkBindBufferMemory2(dev, 1u, &bb2) == VK_SUCCESS);
  VkBindImageMemoryInfo bi2{0, nullptr, tex_img, mem, 0};
  CHECK(fex_vkBindImageMemory2(dev, 1u, &bi2) == VK_SUCCESS);

  VkDescriptorSetLayoutSupport dsl_sup{0, nullptr, VK_FALSE};
  fex_vkGetDescriptorSetLayoutSupport(dev, &dslci, &dsl_sup);
  CHECK(dsl_sup.supported == VK_TRUE);
  fex_vkTrimCommandPool(dev, pool, 0u);

  CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceMemoryProperties2KHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkBindBufferMemory2KHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkGetDescriptorSetLayoutSupportKHR") != nullptr);

  // Wave 10: GTK4 Vulkan entrypoints + Mesa Zink pNext & external properties.
  size_t cache_sz = 0u;
  CHECK(fex_vkGetPipelineCacheData(dev, pc, &cache_sz, nullptr) == VK_SUCCESS && cache_sz == 32u);
  uint8_t small_buf[16]{};
  size_t small_sz = 16u;
  CHECK(fex_vkGetPipelineCacheData(dev, pc, &small_sz, small_buf) == 5 /* VK_INCOMPLETE */);
  uint8_t cache_buf[32]{};
  CHECK(fex_vkGetPipelineCacheData(dev, pc, &cache_sz, cache_buf) == VK_SUCCESS && cache_sz == 32u);
  uint32_t hdr_words[4]{};
  std::memcpy(hdr_words, cache_buf, sizeof(hdr_words));
  CHECK(hdr_words[0] == 32u && hdr_words[1] == 1u && hdr_words[2] == 0x10DEu &&
        hdr_words[3] == 0x2684u && cache_buf[16] == 0xFEu && cache_buf[31] == 0xFEu);

  CHECK(fex_vkMergePipelineCaches(dev, pc, 0u, nullptr) == VK_SUCCESS);
  CHECK(fex_vkGetFenceStatus(dev, fence) == 1 /* VK_NOT_READY */);
  {
    VkDescriptorPool dpool_reset = nullptr;
    CHECK(fex_vkCreateDescriptorPool(dev, &dpci, nullptr, &dpool_reset) == VK_SUCCESS);
    CHECK(fex_vkResetDescriptorPool(dev, dpool_reset, 0u) == VK_SUCCESS);
    fex_vkDestroyDescriptorPool(dev, dpool_reset, nullptr);
  }

  VkPhysicalDeviceExternalSemaphoreInfo ext_sem_in{0, nullptr, 1u};
  VkExternalSemaphoreProperties ext_sem_out{123u, nullptr, 0xFFu, 0xFFu, 0xFFu};
  fex_vkGetPhysicalDeviceExternalSemaphoreProperties(phys, &ext_sem_in, &ext_sem_out);
  CHECK(ext_sem_out.sType == 123u && ext_sem_out.exportFromImportedHandleTypes == 0u &&
        ext_sem_out.compatibleHandleTypes == 0u && ext_sem_out.externalSemaphoreFeatures == 0u);

  VkPhysicalDeviceExternalBufferInfo ext_buf_in{0, nullptr, 0u, 0x10u, 1u};
  VkExternalBufferProperties ext_buf_out{124u, nullptr, {0xFFu, 0xFFu, 0xFFu}};
  fex_vkGetPhysicalDeviceExternalBufferProperties(phys, &ext_buf_in, &ext_buf_out);
  CHECK(ext_buf_out.sType == 124u &&
        ext_buf_out.externalMemoryProperties.externalMemoryFeatures == 0u);

  VkPhysicalDeviceExternalFenceInfo ext_fnc_in{0, nullptr, 1u};
  VkExternalFenceProperties ext_fnc_out{125u, nullptr, 0xFFu, 0xFFu, 0xFFu};
  fex_vkGetPhysicalDeviceExternalFenceProperties(phys, &ext_fnc_in, &ext_fnc_out);
  CHECK(ext_fnc_out.sType == 125u && ext_fnc_out.externalFenceFeatures == 0u);

  VkSamplerYcbcrConversion ycbcr = nullptr;
  VkSamplerYcbcrConversionCreateInfo ycbcr_ci{};
  CHECK(fex_vkCreateSamplerYcbcrConversion(dev, &ycbcr_ci, nullptr, &ycbcr) == VK_SUCCESS &&
        ycbcr != nullptr);
  fex_vkDestroySamplerYcbcrConversion(dev, ycbcr, nullptr);

  VkPhysicalDeviceSamplerYcbcrConversionFeatures yc_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES, nullptr, 0};
  VkPhysicalDeviceDescriptorIndexingFeatures di_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, &yc_f, {}};
  VkPhysicalDeviceBufferDeviceAddressFeatures bda_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, &di_f, 0, 0, 0};
  VkPhysicalDeviceFeatures2 f2_w10{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &bda_f, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w10);
  CHECK(yc_f.samplerYcbcrConversion == VK_TRUE && di_f.fields[19] == VK_TRUE &&
        bda_f.bufferDeviceAddress == VK_TRUE);

  VkPhysicalDeviceSubgroupProperties sg_p{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, nullptr, 0, 0, 0, 0};
  VkPhysicalDeviceDescriptorIndexingProperties di_p{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES, &sg_p, {}};
  VkPhysicalDeviceProperties2 p2_w10{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &di_p, {}};
  fex_vkGetPhysicalDeviceProperties2(phys, &p2_w10);
  CHECK(sg_p.subgroupSize == 32u && di_p.fields[0] == 4096u);

  CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkGetPipelineCacheData") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCreateSamplerYcbcrConversionKHR") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkGetImageSubresourceLayout") != nullptr);

  // Wave 11: Mesa 25.2 Zink extensions, vkCmdBindVertexBuffers2{,EXT}, dynamic state 2.
  uint32_t w11_ext_count = 0u;
  CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &w11_ext_count, nullptr) ==
        VK_SUCCESS);
  std::vector<VkExtensionProperties> w11_exts(w11_ext_count);
  CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &w11_ext_count, w11_exts.data()) ==
        VK_SUCCESS);
  auto has_ext = [&](const char* target) {
    for (const auto& e : w11_exts) {
      if (std::strcmp(e.extensionName, target) == 0) return true;
    }
    return false;
  };
  CHECK(has_ext("VK_KHR_maintenance3") && has_ext("VK_KHR_bind_memory2") &&
        has_ext("VK_KHR_get_memory_requirements2") && has_ext("VK_KHR_dedicated_allocation") &&
        has_ext("VK_KHR_external_memory") && has_ext("VK_KHR_external_semaphore") &&
        has_ext("VK_KHR_external_fence") && has_ext("VK_EXT_extended_dynamic_state2") &&
        has_ext("VK_KHR_swapchain_mutable_format") && has_ext("VK_KHR_image_format_list"));

  VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2_f{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT, nullptr, 0, 0, 0};
  VkPhysicalDeviceFeatures2 f2_w11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &eds2_f, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w11);
  CHECK(eds2_f.extendedDynamicState2 == VK_TRUE && eds2_f.extendedDynamicState2LogicOp == VK_TRUE &&
        eds2_f.extendedDynamicState2PatchControlPoints == VK_TRUE);

  // Wave 36: verify DXVK 2.4.1 pNext sType values and Vulkan 1.2 / EDS / Robustness2 / CustomBorderColor chains.
  struct TestVk13Features {
    uint32_t sType;
    void* pNext;
    VkBool32 fields[16];
  };
  TestVk13Features vk13_f{53u, nullptr, {}};
  VkPhysicalDeviceVulkan12Features vk12_f{51u, &vk13_f, {}};
  VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_w36{1000267000u, &vk12_f, VK_FALSE};
  VkPhysicalDeviceRobustness2FeaturesEXT r2_w36{1000286000u, &eds_w36, VK_FALSE, VK_FALSE, VK_FALSE};
  VkPhysicalDeviceCustomBorderColorFeaturesEXT cb_w36{1000287002u, &r2_w36, VK_FALSE, VK_FALSE};
  VkPhysicalDeviceFeatures2 f2_w36{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &cb_w36, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w36);
  CHECK(vk12_f.fields[37] == VK_TRUE && eds_w36.extendedDynamicState == VK_TRUE &&
        r2_w36.robustBufferAccess2 == VK_TRUE && r2_w36.nullDescriptor == VK_TRUE &&
        cb_w36.customBorderColors == VK_TRUE && cb_w36.customBorderColorWithoutFormat == VK_TRUE);

  // Wave 39: verify DXVK 2.x Maintenance4, DepthStencilResolve, TransformFeedback, Robustness2, CustomBorderColor.
  VkPhysicalDeviceMaintenance4Features m4_f_w39{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, nullptr, VK_FALSE};
  VkPhysicalDeviceTransformFeedbackFeaturesEXT tf_f_w39{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, &m4_f_w39, VK_TRUE, VK_TRUE};
  VkPhysicalDeviceFeatures2 f2_w39{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &tf_f_w39, {}};
  fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w39);
  CHECK(m4_f_w39.maintenance4 == VK_TRUE && tf_f_w39.transformFeedback == VK_TRUE);

  VkPhysicalDeviceMaintenance4Properties m4_p_w39{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES, nullptr, 0};
  VkPhysicalDeviceDepthStencilResolveProperties dsr_p_w39{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES, &m4_p_w39, 0, 0, VK_FALSE, VK_FALSE};
  VkPhysicalDeviceTransformFeedbackPropertiesEXT tf_p_w39{};
  tf_p_w39.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT;
  tf_p_w39.pNext = &dsr_p_w39;
  VkPhysicalDeviceRobustness2PropertiesEXT r2_p_w39{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT, &tf_p_w39, 0, 0};
  VkPhysicalDeviceCustomBorderColorPropertiesEXT cb_p_w39{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT, &r2_p_w39, 0};
  VkPhysicalDeviceProperties2 p2_w39{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &cb_p_w39, {}};
  fex_vkGetPhysicalDeviceProperties2(phys, &p2_w39);
  CHECK(m4_p_w39.maxBufferSize >= 256ull * 1024ull * 1024ull);
  CHECK(dsr_p_w39.supportedDepthResolveModes == 1u);
  CHECK(r2_p_w39.robustStorageBufferAccessSizeAlignment == 4ull && r2_p_w39.robustUniformBufferAccessSizeAlignment == 256ull);
  CHECK(cb_p_w39.maxCustomBorderColorSamplers == 4096u);

  // Wave 42: verify EnumeratePhysicalDeviceGroups, IDProperties, GetDeviceQueue2, CreateImageView, CreateSampler.
  uint32_t grp_count = 0;
  CHECK(fex_vkEnumeratePhysicalDeviceGroups(inst, &grp_count, nullptr) == VK_SUCCESS && grp_count == 1);
  VkPhysicalDeviceGroupProperties grp_props{};
  grp_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
  CHECK(fex_vkEnumeratePhysicalDeviceGroups(inst, &grp_count, &grp_props) == VK_SUCCESS &&
        grp_count == 1 && grp_props.physicalDeviceCount == 1 && grp_props.physicalDevices[0] == phys &&
        grp_props.subsetAllocation == VK_FALSE);

  VkPhysicalDeviceIDProperties id_props_w42{};
  id_props_w42.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  VkPhysicalDeviceProperties2 p2_id_w42{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id_props_w42, {}};
  fex_vkGetPhysicalDeviceProperties2(phys, &p2_id_w42);
  CHECK(id_props_w42.deviceUUID[0] == 0xFE && id_props_w42.driverUUID[0] == 0x86 &&
        id_props_w42.deviceLUIDValid == VK_FALSE);

  VkDeviceQueueInfo2 dq2_info{0, nullptr, 0, 0, 0};
  VkQueue dq2_q = nullptr;
  fex_vkGetDeviceQueue2(dev, &dq2_info, &dq2_q);
  CHECK(dq2_q != nullptr);

  mock.decoded.clear();
  VkCommandBuffer w11_cmd = nullptr;
  CHECK(fex_vkAllocateCommandBuffers(dev, &cb_alloc, &w11_cmd) == VK_SUCCESS);
  CHECK(fex_vkBeginCommandBuffer(w11_cmd, &cbbi) == VK_SUCCESS);
  VkDeviceSize vb2_off = 16ull, vb2_sz = 128ull, vb2_str = 32ull;
  fex_vkCmdBindVertexBuffers2(w11_cmd, 1u, 1u, &buf, &vb2_off, &vb2_sz, &vb2_str);
  fex_vkCmdSetPatchControlPointsEXT(w11_cmd, 3u);
  fex_vkCmdSetRasterizerDiscardEnable(w11_cmd, VK_FALSE);
  fex_vkCmdSetDepthBiasEnable(w11_cmd, VK_TRUE);
  fex_vkCmdSetLogicOpEXT(w11_cmd, 3u);
  fex_vkCmdSetPrimitiveRestartEnable(w11_cmd, VK_FALSE);
  CHECK(fex_vkEndCommandBuffer(w11_cmd) == VK_SUCCESS);
  VkSubmitInfo w11_sub{0, nullptr, 0, nullptr, nullptr, 1, &w11_cmd, 0, nullptr};
  CHECK(fex_vkQueueSubmit(queue, 1, &w11_sub, nullptr) == VK_SUCCESS);

  bool saw_vb2 = false;
  for (const auto& c : mock.decoded) {
    if (c.type == FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS && c.w0 == 1u) {
      saw_vb2 = true;
    }
  }
  CHECK(saw_vb2);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdBindVertexBuffers2EXT") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdSetPrimitiveRestartEnableEXT") != nullptr);
  CHECK(fex_vkGetDeviceProcAddr(dev, "vkCmdSetPatchControlPointsEXT") != nullptr);

  fex_vkDestroyRenderPass(dev, load_rp4, nullptr);
  fex_vkDestroyFramebuffer(dev, mrt_fb, nullptr);
  fex_vkDestroyImageView(dev, mrt_v0, nullptr);
  fex_vkDestroyImageView(dev, mrt_v1, nullptr);
  fex_vkDestroyImageView(dev, mrt_vd, nullptr);
  fex_vkDestroyImage(dev, mrt_c0, nullptr);
  fex_vkDestroyImage(dev, mrt_c1, nullptr);
  fex_vkDestroyImage(dev, mrt_depth, nullptr);
  fex_vkDestroyPipelineLayout(dev, pl4, nullptr);

  fex_vkDestroyPipelineCache(dev, pc, nullptr);
  fex_vkDestroyFramebuffer(dev, fb, nullptr);
  fex_vkDestroyRenderPass(dev, rp, nullptr);
  fex_vkDestroySemaphore(dev, sem, nullptr);
  fex_vkDestroyFence(dev, fence, nullptr);
  fex_vkDestroySampler(dev, smp, nullptr);
  fex_vkDestroyImageView(dev, tex_view, nullptr);
  fex_vkDestroyImage(dev, tex_img, nullptr);
  fex_vkDestroyShaderModule(dev, cs_mod, nullptr);
  fex_vkDestroyShaderModule(dev, vs_mod, nullptr);
  fex_vkDestroyShaderModule(dev, fs_mod, nullptr);
  // Wave 57: verify VK_KHR_wayland_surface discovery, presentation support, surface creation,
  // DXVK-friendly surface capabilities/formats/present modes, and swapchain creation.
  {
    uint32_t ext_count = 0;
    CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) == VK_SUCCESS);
    CHECK(ext_count >= 4u);
    std::vector<VkExtensionProperties> exts(ext_count);
    CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, exts.data()) == VK_SUCCESS);
    auto has_ext = [&](const char* name) {
      for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
      }
      return false;
    };
    CHECK(has_ext("VK_KHR_surface"));
    CHECK(has_ext("VK_KHR_wayland_surface"));
    CHECK(has_ext("VK_KHR_xlib_surface"));
    CHECK(has_ext("VK_KHR_xcb_surface"));

    CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceWaylandPresentationSupportKHR") != nullptr);
    CHECK(fex_vkGetInstanceProcAddr(inst, "vkCreateWaylandSurfaceKHR") != nullptr);
    CHECK(fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(phys, 0u, nullptr) == VK_TRUE);

    VkWaylandSurfaceCreateInfoKHR wl_sci{};
    wl_sci.sType = 1000006000u; // VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR
    VkSurfaceKHR wl_surf = nullptr;
    CHECK(fex_vkCreateWaylandSurfaceKHR(inst, &wl_sci, nullptr, &wl_surf) == VK_SUCCESS);
    CHECK(wl_surf != nullptr);

    VkSurfaceCapabilitiesKHR caps{};
    CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, wl_surf, &caps) == VK_SUCCESS);
    CHECK(caps.minImageCount == 2u && caps.maxImageCount >= 3u);
    CHECK(caps.maxImageExtent.width >= 640u && caps.maxImageExtent.height >= 480u);
    CHECK((caps.supportedTransforms & 1u) != 0u);
    CHECK((caps.supportedCompositeAlpha & 1u) != 0u);
    CHECK((caps.supportedUsageFlags & 0x13u) == 0x13u);

    uint32_t fmt_count = 0;
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, wl_surf, &fmt_count, nullptr) == VK_SUCCESS);
    CHECK(fmt_count >= 3u);
    std::vector<VkSurfaceFormatKHR> fmts(fmt_count);
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, wl_surf, &fmt_count, fmts.data()) == VK_SUCCESS);
    auto has_fmt = [&](uint32_t f) {
      for (const auto& sf : fmts) {
        if (sf.format == f) return true;
      }
      return false;
    };
    CHECK(has_fmt(VK_FORMAT_B8G8R8A8_UNORM));
    CHECK(has_fmt(37u)); // VK_FORMAT_R8G8B8A8_UNORM
    CHECK(has_fmt(VK_FORMAT_B8G8R8A8_SRGB));

    uint32_t pm_count = 0;
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, wl_surf, &pm_count, nullptr) == VK_SUCCESS);
    CHECK(pm_count >= 1u);
    std::vector<uint32_t> pms(pm_count);
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, wl_surf, &pm_count, pms.data()) == VK_SUCCESS);
    CHECK(pms[0] == VK_PRESENT_MODE_FIFO_KHR);

    VkSwapchainCreateInfoKHR wl_sc_ci{};
    wl_sc_ci.surface = wl_surf;
    wl_sc_ci.minImageCount = 2u;
    wl_sc_ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    wl_sc_ci.imageExtent = {640u, 480u};
    VkSwapchainKHR wl_sc = nullptr;
    CHECK(fex_vkCreateSwapchainKHR(dev, &wl_sc_ci, nullptr, &wl_sc) == VK_SUCCESS);
    CHECK(wl_sc != nullptr);
    uint32_t sc_img_count = 0;
    CHECK(fex_vkGetSwapchainImagesKHR(dev, wl_sc, &sc_img_count, nullptr) == VK_SUCCESS);
    CHECK(sc_img_count == 2u);
    fex_vkDestroySwapchainKHR(dev, wl_sc, nullptr);
    fex_vkDestroySurfaceKHR(inst, wl_surf, nullptr);
  }

  // Wave 59: verify Xlib/Xcb surface creation, presentation support, surface support, and swapchain on Xlib surface.
  {
    CHECK(fex_vkGetInstanceProcAddr(inst, "vkCreateXlibSurfaceKHR") != nullptr);
    CHECK(fex_vkGetInstanceProcAddr(inst, "vkCreateXcbSurfaceKHR") != nullptr);
    CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceXlibPresentationSupportKHR") != nullptr);
    CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceXcbPresentationSupportKHR") != nullptr);
    CHECK(fex_vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceSurfaceSupportKHR") != nullptr);

    CHECK(fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(phys, 0u, nullptr, 0ul) == VK_TRUE);
    CHECK(fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(phys, 0u, nullptr, 0u) == VK_TRUE);

    VkXlibSurfaceCreateInfoKHR xlib_sci{};
    xlib_sci.sType = 1000004000u; // VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR
    VkSurfaceKHR xlib_surf = nullptr;
    CHECK(fex_vkCreateXlibSurfaceKHR(inst, &xlib_sci, nullptr, &xlib_surf) == VK_SUCCESS);
    CHECK(xlib_surf != nullptr);

    VkXcbSurfaceCreateInfoKHR xcb_sci{};
    xcb_sci.sType = 1000005000u; // VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR
    VkSurfaceKHR xcb_surf = nullptr;
    CHECK(fex_vkCreateXcbSurfaceKHR(inst, &xcb_sci, nullptr, &xcb_surf) == VK_SUCCESS);
    CHECK(xcb_surf != nullptr);

    VkBool32 xlib_supported = VK_FALSE;
    CHECK(fex_vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0u, xlib_surf, &xlib_supported) == VK_SUCCESS);
    CHECK(xlib_supported == VK_TRUE);
    VkBool32 xcb_supported = VK_FALSE;
    CHECK(fex_vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0u, xcb_surf, &xcb_supported) == VK_SUCCESS);
    CHECK(xcb_supported == VK_TRUE);

    VkSwapchainCreateInfoKHR xlib_sc_ci{};
    xlib_sc_ci.surface = xlib_surf;
    xlib_sc_ci.minImageCount = 2u;
    xlib_sc_ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    xlib_sc_ci.imageExtent = {640u, 480u};
    VkSwapchainKHR xlib_sc = nullptr;
    CHECK(fex_vkCreateSwapchainKHR(dev, &xlib_sc_ci, nullptr, &xlib_sc) == VK_SUCCESS);
    CHECK(xlib_sc != nullptr);
    uint32_t xlib_img_count = 0;
    CHECK(fex_vkGetSwapchainImagesKHR(dev, xlib_sc, &xlib_img_count, nullptr) == VK_SUCCESS);
    CHECK(xlib_img_count == 2u);

    fex_vkDestroySwapchainKHR(dev, xlib_sc, nullptr);
    fex_vkDestroySurfaceKHR(inst, xcb_surf, nullptr);
    fex_vkDestroySurfaceKHR(inst, xlib_surf, nullptr);
  }

  // Wave 62: verify DXVK v2.4.1 WSI instance extensions, non-null & null handle resilience.
  {
    uint32_t ext_count = 0;
    CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) == VK_SUCCESS && ext_count >= 5u);
    std::vector<VkExtensionProperties> exts(ext_count);
    CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, exts.data()) == VK_SUCCESS);
    auto has_ext = [&](const char* target) {
      for (const auto& e : exts) {
        if (std::string(e.extensionName) == target) return true;
      }
      return false;
    };
    CHECK(has_ext("VK_KHR_surface"));
    CHECK(has_ext("VK_KHR_wayland_surface"));
    CHECK(has_ext("VK_KHR_xcb_surface"));
    CHECK(has_ext("VK_KHR_xlib_surface"));
    CHECK(has_ext("VK_KHR_get_physical_device_properties2"));

    int dummy_display = 1;
    CHECK(fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(phys, 0u, &dummy_display) == VK_TRUE);
    CHECK(fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(phys, 0u, &dummy_display, 1ul) == VK_TRUE);
    CHECK(fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(phys, 0u, &dummy_display, 1u) == VK_TRUE);
    CHECK(fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(nullptr, 0u, nullptr) == VK_TRUE);

    CHECK(fex_vkCreateWaylandSurfaceKHR(inst, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateXlibSurfaceKHR(inst, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateXcbSurfaceKHR(inst, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    VkSurfaceKHR null_info_surf = nullptr;
    CHECK(fex_vkCreateWaylandSurfaceKHR(nullptr, nullptr, nullptr, &null_info_surf) == VK_SUCCESS && null_info_surf != nullptr);
    fex_vkDestroySurfaceKHR(inst, null_info_surf, nullptr);
    fex_vkDestroySurfaceKHR(inst, nullptr, nullptr);

    CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0u, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    VkSurfaceCapabilitiesKHR null_caps{};
    CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(nullptr, nullptr, &null_caps) == VK_SUCCESS);
    CHECK(null_caps.minImageCount >= 2u && null_caps.maxImageCount >= 3u);
    uint32_t null_fmt_count = 0;
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(nullptr, nullptr, &null_fmt_count, nullptr) == VK_SUCCESS && null_fmt_count >= 3u);
    uint32_t null_pm_count = 0;
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(nullptr, nullptr, &null_pm_count, nullptr) == VK_SUCCESS && null_pm_count >= 1u);
  }

  // Wave 64: verify Vulkan 1.3.0, new instance extensions, and VkPhysicalDeviceVulkan13Features/Properties.
  {
    uint32_t api_ver = 0;
    CHECK(fex_vkEnumerateInstanceVersion(&api_ver) == VK_SUCCESS);
    CHECK(api_ver == VK_MAKE_API_VERSION(0, 1, 3, 0));

    VkPhysicalDeviceProperties pdp{};
    fex_vkGetPhysicalDeviceProperties(phys, &pdp);
    CHECK(pdp.apiVersion == VK_MAKE_API_VERSION(0, 1, 3, 0));

    uint32_t ext_count = 0;
    CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) == VK_SUCCESS);
    std::vector<VkExtensionProperties> exts(ext_count);
    CHECK(fex_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, exts.data()) == VK_SUCCESS);
    auto has_ext = [&](const char* target) {
      for (const auto& e : exts) {
        if (std::string(e.extensionName) == target) return true;
      }
      return false;
    };
    CHECK(has_ext("VK_KHR_get_surface_capabilities2"));
    CHECK(has_ext("VK_EXT_swapchain_colorspace"));
    CHECK(has_ext("VK_EXT_debug_utils"));
    CHECK(has_ext("VK_EXT_surface_maintenance1"));

    VkPhysicalDeviceVulkan13Features f13{};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &f13;
    fex_vkGetPhysicalDeviceFeatures2(phys, &f2);
    CHECK(f13.robustImageAccess == VK_TRUE);
    CHECK(f13.inlineUniformBlock == VK_TRUE);
    CHECK(f13.descriptorBindingInlineUniformBlockUpdateAfterBind == VK_TRUE);
    CHECK(f13.pipelineCreationCacheControl == VK_TRUE);
    CHECK(f13.privateData == VK_TRUE);
    CHECK(f13.shaderDemoteToHelperInvocation == VK_TRUE);
    CHECK(f13.shaderTerminateInvocation == VK_TRUE);
    CHECK(f13.subgroupSizeControl == VK_TRUE);
    CHECK(f13.computeFullSubgroups == VK_TRUE);
    CHECK(f13.synchronization2 == VK_TRUE);
    CHECK(f13.textureCompressionASTC_HDR == VK_FALSE);
    CHECK(f13.shaderZeroInitializeWorkgroupMemory == VK_TRUE);
    CHECK(f13.dynamicRendering == VK_TRUE);
    CHECK(f13.shaderIntegerDotProduct == VK_TRUE);
    CHECK(f13.maintenance4 == VK_TRUE);

    VkPhysicalDeviceVulkan13Properties p13{};
    p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &p13;
    fex_vkGetPhysicalDeviceProperties2(phys, &p2);
    CHECK(p13.minSubgroupSize == 32u);
    CHECK(p13.maxSubgroupSize == 32u);
    CHECK(p13.maxComputeWorkgroupSubgroups == 32u);
    CHECK(p13.requiredSubgroupSizeStages == 0x3Fu);
    CHECK(p13.maxInlineUniformBlockSize == 256u);
    CHECK(p13.maxPerStageDescriptorInlineUniformBlocks == 4u);
    CHECK(p13.maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks == 4u);
    CHECK(p13.maxDescriptorSetInlineUniformBlocks == 4u);
    CHECK(p13.maxDescriptorSetUpdateAfterBindInlineUniformBlocks == 4u);
    CHECK(p13.maxInlineUniformTotalSize == 1024u);
    CHECK(p13.maxBufferSize == 256ull * 1024ull * 1024ull);
  }

  // Wave 65: Vulkan 1.3 buffer/image memory requirements compatibility checks
  {
    VkBufferCreateInfo bci{};
    bci.size = 1000;
    VkBuffer buf = 0;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf) == VK_SUCCESS);
    VkBufferMemoryRequirementsInfo2 binfo{};
    binfo.buffer = buf;
    VkMemoryRequirements2 breq2{};
    fex_vkGetBufferMemoryRequirements2(dev, &binfo, &breq2);
    CHECK(breq2.memoryRequirements.size >= 1000);
    CHECK(breq2.memoryRequirements.alignment == 256);
    CHECK(breq2.memoryRequirements.memoryTypeBits != 0);
    fex_vkDestroyBuffer(dev, buf, nullptr);

    VkImageCreateInfo ici{};
    ici.extent = {64, 32, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    VkImage img = 0;
    CHECK(fex_vkCreateImage(dev, &ici, nullptr, &img) == VK_SUCCESS);
    VkImageMemoryRequirementsInfo2 iinfo{};
    iinfo.image = img;
    VkMemoryRequirements2 ireq2{};
    fex_vkGetImageMemoryRequirements2(dev, &iinfo, &ireq2);
    CHECK(ireq2.memoryRequirements.size >= 64ull * 32ull * 4ull);
    CHECK(ireq2.memoryRequirements.alignment == 256);
    CHECK(ireq2.memoryRequirements.memoryTypeBits != 0);
    fex_vkDestroyImage(dev, img, nullptr);
  }

  // Wave 66: DXVK v2.4.1 required physical device features & device extensions
  {
    VkPhysicalDeviceFeatures feats{};
    fex_vkGetPhysicalDeviceFeatures(phys, &feats);
    static constexpr uint32_t kRequiredFeatures[] = {
        2,  3,  4,  6,  7,  8,  9,  10, 11, 12, 13, 18, 19,
        22, 23, 25, 26, 33, 34, 35, 36, 37, 38, 39, 40, 41,
    };
    for (uint32_t idx : kRequiredFeatures) {
      CHECK(feats.features[idx] == VK_TRUE);
    }

    uint32_t ext_count = 0;
    CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &ext_count, nullptr) == VK_SUCCESS);
    CHECK(ext_count > 0);
    std::vector<VkExtensionProperties> exts(ext_count);
    CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &ext_count, exts.data()) == VK_SUCCESS);
    auto has_ext = [&](const char* name) {
      for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
          return true;
        }
      }
      return false;
    };
    static constexpr const char* kRequiredExts[] = {
        "VK_EXT_robustness2",
        "VK_EXT_custom_border_color",
        "VK_EXT_depth_clip_enable",
        "VK_EXT_vertex_attribute_divisor",
        "VK_KHR_maintenance4",
        "VK_KHR_driver_properties",
        "VK_KHR_shader_float_controls",
        "VK_KHR_spirv_1_4",
        "VK_KHR_image_format_list",
        "VK_KHR_swapchain_mutable_format",
        "VK_EXT_line_rasterization",
        "VK_EXT_extended_dynamic_state3",
    };
    for (const char* name : kRequiredExts) {
      CHECK(has_ext(name));
    }
    CHECK(has_ext("VK_EXT_transform_feedback"));
  }

  // Wave 67: Exact VkPhysicalDeviceLimits offsets/values & DXVK v2.4.1 format properties
  {
    VkPhysicalDeviceProperties props{};
    fex_vkGetPhysicalDeviceProperties(phys, &props);
    auto read_u32 = [&](size_t off) {
      uint32_t v = 0;
      std::memcpy(&v, props.limits.raw + off, sizeof(v));
      return v;
    };
    auto read_u64 = [&](size_t off) {
      uint64_t v = 0;
      std::memcpy(&v, props.limits.raw + off, sizeof(v));
      return v;
    };
    auto read_f32 = [&](size_t off) {
      float v = 0.0f;
      std::memcpy(&v, props.limits.raw + off, sizeof(v));
      return v;
    };
    CHECK(read_u64(48) == 256ull);     // bufferImageGranularity
    CHECK(read_u32(84) == 64u);        // maxPerStageDescriptorStorageImages
    CHECK(read_u32(88) == 4u);         // maxPerStageDescriptorInputAttachments
    CHECK(read_u32(96) == 64u);        // maxDescriptorSetSamplers
    CHECK(read_u32(136) == 2047u);     // maxVertexInputAttributeOffset
    CHECK(read_u32(140) == 2048u);     // maxVertexInputBindingStride
    CHECK(read_u32(144) == 128u);      // maxVertexOutputComponents
    CHECK(read_u32(200) == 128u);      // maxFragmentInputComponents
    CHECK(read_u32(204) == 8u);        // maxFragmentOutputAttachments
    CHECK(read_u32(216) == 32768u);    // maxComputeSharedMemorySize
    CHECK(read_u32(232) == 1024u);     // maxComputeWorkGroupInvocations
    CHECK(read_u32(260) == 0xFFFFFFFFu); // maxDrawIndexedIndexValue
    CHECK(read_u32(264) == 65535u);    // maxDrawIndirectCount
    CHECK(read_f32(268) == 16.0f);     // maxSamplerLodBias
    CHECK(read_u32(392) == 8u);        // maxColorAttachments
    CHECK(read_u32(416) == 1u);        // maxSampleMaskWords
    CHECK(read_u32(428) == 8u);        // maxClipDistances
    CHECK(read_u32(432) == 8u);        // maxCullDistances
    CHECK(read_u32(436) == 8u);        // maxCombinedClipAndCullDistances
    CHECK(read_f32(448) == 64.0f);     // pointSizeRange[1]
    CHECK(read_f32(460) == 1.0f);      // pointSizeGranularity
    CHECK(read_f32(464) == 1.0f);      // lineWidthGranularity

    for (uint32_t fmt : {44u, 50u, 37u, 43u, 97u, 109u, 100u, 9u, 64u, 122u}) {
      VkFormatProperties fp{};
      fex_vkGetPhysicalDeviceFormatProperties(phys, fmt, &fp);
      CHECK((fp.optimalTilingFeatures & 0xDD83u) == 0xDD83u);
      CHECK((fp.linearTilingFeatures & 0xDD83u) == 0xDD83u);
      CHECK((fp.bufferFeatures & 0x40u) == 0x40u); // VERTEX_BUFFER_BIT
    }
    for (uint32_t dfmt : {124u, 126u, 129u, 130u}) {
      VkFormatProperties fp{};
      fex_vkGetPhysicalDeviceFormatProperties(phys, dfmt, &fp);
      CHECK((fp.optimalTilingFeatures & 0xC601u) == 0xC601u);
    }
  }

  // Wave 68: Xlib/Xcb WSI vkGetInstanceProcAddr lookup & presentation support
  {
    static constexpr const char* kX11WsiProcs[] = {
        "vkCreateXlibSurfaceKHR",
        "vkCreateXcbSurfaceKHR",
        "vkGetPhysicalDeviceXlibPresentationSupportKHR",
        "vkGetPhysicalDeviceXcbPresentationSupportKHR",
        "vkGetPhysicalDeviceSurfaceSupportKHR",
        "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
        "vkGetPhysicalDeviceSurfaceFormatsKHR",
        "vkGetPhysicalDeviceSurfacePresentModesKHR",
        "vkCreateSwapchainKHR",
        "vkGetSwapchainImagesKHR",
        "vkAcquireNextImageKHR",
        "vkQueuePresentKHR",
    };
    for (const char* name : kX11WsiProcs) {
      CHECK(fex_vkGetInstanceProcAddr(inst, name) != nullptr);
    }
    CHECK(fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(phys, 0, nullptr, 0) == VK_TRUE);
    CHECK(fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(phys, 0, nullptr, 0) == VK_TRUE);
  }

  // Wave 69: Surface capabilities, formats, and present modes for DXVK v2.4.1 swapchain
  {
    VkSurfaceCapabilitiesKHR caps{};
    CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps) == VK_SUCCESS);
    CHECK(caps.minImageCount <= 2u);
    CHECK(caps.maxImageCount >= 8u);
    CHECK(caps.currentExtent.width == 0xFFFFFFFFu && caps.currentExtent.height == 0xFFFFFFFFu);
    CHECK((caps.supportedCompositeAlpha & 0x1u) != 0u); // VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
    CHECK((caps.supportedUsageFlags & 0x13u) == 0x13u); // COLOR_ATTACHMENT | TRANSFER_SRC | TRANSFER_DST

    uint32_t fmt_count = 0;
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, nullptr) == VK_SUCCESS);
    std::vector<VkSurfaceFormatKHR> fmts(fmt_count);
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, fmts.data()) == VK_SUCCESS);
    auto has_fmt = [&](uint32_t f) {
      for (const auto& sf : fmts) {
        if (sf.format == f) return true;
      }
      return false;
    };
    CHECK(has_fmt(VK_FORMAT_B8G8R8A8_UNORM));
    CHECK(has_fmt(VK_FORMAT_B8G8R8A8_SRGB));
    CHECK(has_fmt(37u)); // VK_FORMAT_R8G8B8A8_UNORM

    uint32_t pm_count = 0;
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, nullptr) == VK_SUCCESS);
    std::vector<uint32_t> pms(pm_count);
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, pms.data()) == VK_SUCCESS);
    auto has_pm = [&](uint32_t m) {
      for (uint32_t pm : pms) {
        if (pm == m) return true;
      }
      return false;
    };
    CHECK(has_pm(VK_PRESENT_MODE_FIFO_KHR));
    CHECK(has_pm(VK_PRESENT_MODE_IMMEDIATE_KHR));
    CHECK(has_pm(1u)); // VK_PRESENT_MODE_MAILBOX_KHR
  }

  // Wave 71: DXVK v2.4.1 properties2/features2/memoryProperties2 + graphics pipeline & present
  {
    VkPhysicalDeviceDriverProperties dp{};
    dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceVulkan12Properties p12{};
    p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
    p12.pNext = &dp;
    VkPhysicalDeviceVulkan13Properties p13{};
    p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
    p13.pNext = &p12;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &p13;
    fex_vkGetPhysicalDeviceProperties2(phys, &props2);
    CHECK(props2.properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0));
    CHECK(p12.driverID == 1u);
    CHECK(std::strcmp(p12.driverName, "FEX WebGPU") == 0);
    CHECK(p13.minSubgroupSize == 32u && p13.maxSubgroupSize == 32u);
    CHECK(dp.driverID == 1u);

    VkPhysicalDeviceVulkan13Features f13{};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceFeatures2 feats2{};
    feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    feats2.pNext = &f13;
    fex_vkGetPhysicalDeviceFeatures2(phys, &feats2);
    CHECK(f13.dynamicRendering == VK_TRUE);
    CHECK(f13.synchronization2 == VK_TRUE);
    CHECK(f13.maintenance4 == VK_TRUE);

    VkPhysicalDeviceMemoryProperties2 mp2{};
    mp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    fex_vkGetPhysicalDeviceMemoryProperties2(phys, &mp2);
    CHECK(mp2.memoryProperties.memoryTypeCount >= 2u);
    CHECK(mp2.memoryProperties.memoryHeapCount >= 1u);

    uint32_t dummy_vp_state[8] = {0, 0, 0, 1, 0, 0, 1, 0}; // dynamic viewport/scissor (null ptrs)
    VkGraphicsPipelineCreateInfo gpci{};
    gpci.pViewportState = dummy_vp_state;
    gpci.pDynamicState = dummy_vp_state;
    VkPipeline gp = nullptr;
    CHECK(fex_vkCreateGraphicsPipelines(dev, nullptr, 1u, &gpci, nullptr, &gp) == VK_SUCCESS);
    CHECK(gp != nullptr);
    fex_vkDestroyPipeline(dev, gp, nullptr);

    CHECK(fex_vkQueuePresentKHR(nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkPresentInfoKHR pi{};
    pi.swapchainCount = 1u;
    pi.pSwapchains = &swapchain;
    uint32_t img_idx = 0u;
    pi.pImageIndices = &img_idx;
    VkResult pres = VK_ERROR_INITIALIZATION_FAILED;
    pi.pResults = &pres;
    CHECK(fex_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS);
    CHECK(pres == VK_SUCCESS);
  }

  // Wave 72: X11 WSI surface creation & support audit
  {
    VkXlibSurfaceCreateInfoKHR xlib_ci{};
    VkSurfaceKHR xlib_surf = nullptr;
    CHECK(fex_vkCreateXlibSurfaceKHR(inst, &xlib_ci, nullptr, &xlib_surf) == VK_SUCCESS);
    CHECK(xlib_surf != nullptr);
    VkBool32 sup = VK_FALSE;
    CHECK(fex_vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0u, xlib_surf, &sup) == VK_SUCCESS);
    CHECK(sup == VK_TRUE);
    fex_vkDestroySurfaceKHR(inst, xlib_surf, nullptr);

    VkXcbSurfaceCreateInfoKHR xcb_ci{};
    VkSurfaceKHR xcb_surf = nullptr;
    CHECK(fex_vkCreateXcbSurfaceKHR(inst, &xcb_ci, nullptr, &xcb_surf) == VK_SUCCESS);
    CHECK(xcb_surf != nullptr);
    sup = VK_FALSE;
    CHECK(fex_vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0u, xcb_surf, &sup) == VK_SUCCESS);
    CHECK(sup == VK_TRUE);
    fex_vkDestroySurfaceKHR(inst, xcb_surf, nullptr);

    CHECK(fex_vkGetDeviceProcAddr(dev, "vkCreateSwapchainKHR") != nullptr);
    CHECK(fex_vkGetDeviceProcAddr(dev, "vkQueuePresentKHR") != nullptr);
  }

  // Wave 73: Swapchain + AcquireNextImageKHR (fence/semaphore signaling + wrap) + Present
  {
    VkSwapchainCreateInfoKHR sci{};
    sci.surface = surface;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = {640u, 480u};
    VkSwapchainKHR sc = nullptr;
    CHECK(fex_vkCreateSwapchainKHR(dev, &sci, nullptr, &sc) == VK_SUCCESS);
    CHECK(sc != nullptr);

    VkFenceCreateInfo fci{};
    VkFence acq_fence = nullptr;
    CHECK(fex_vkCreateFence(dev, &fci, nullptr, &acq_fence) == VK_SUCCESS);
    VkSemaphoreCreateInfo smci{};
    VkSemaphore acq_sem = nullptr;
    CHECK(fex_vkCreateSemaphore(dev, &smci, nullptr, &acq_sem) == VK_SUCCESS);

    uint32_t idx0 = 99u;
    CHECK(fex_vkAcquireNextImageKHR(dev, sc, UINT64_MAX, acq_sem, acq_fence, &idx0) == VK_SUCCESS);
    CHECK(idx0 == 0u);
    CHECK(fex_vkGetFenceStatus(dev, acq_fence) == VK_SUCCESS);
    CHECK(fex_vkWaitForFences(dev, 1u, &acq_fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(fex_vkResetFences(dev, 1u, &acq_fence) == VK_SUCCESS);

    uint32_t idx1 = 99u, idx2 = 99u, idx3 = 99u;
    CHECK(fex_vkAcquireNextImageKHR(dev, sc, UINT64_MAX, nullptr, nullptr, &idx1) == VK_SUCCESS);
    CHECK(fex_vkAcquireNextImageKHR(dev, sc, UINT64_MAX, nullptr, nullptr, &idx2) == VK_SUCCESS);
    CHECK(fex_vkAcquireNextImageKHR(dev, sc, UINT64_MAX, nullptr, nullptr, &idx3) == VK_SUCCESS);
    CHECK(idx1 == 1u && idx2 == 2u && idx3 == 0u);

    VkPresentInfoKHR pi{};
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &idx0;
    CHECK(fex_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS);

    fex_vkDestroySemaphore(dev, acq_sem, nullptr);
    fex_vkDestroyFence(dev, acq_fence, nullptr);
    fex_vkDestroySwapchainKHR(dev, sc, nullptr);
  }

  // Wave 74: DXVK D3D11 + D3D9 startup path (Device, Queue, ImageView, RenderPass, Framebuffer)
  {
    VkQueue q0 = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q0);
    CHECK(q0 == queue);

    VkImageCreateInfo ici{};
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {320u, 240u, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    VkImage color_img = 0;
    CHECK(fex_vkCreateImage(dev, &ici, nullptr, &color_img) == VK_SUCCESS);

    VkImageViewCreateInfo ivci{};
    ivci.image = color_img;
    ivci.viewType = 1u; // VK_IMAGE_VIEW_TYPE_2D
    ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
    ivci.subresourceRange = {0x1u, 0u, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu}; // VK_REMAINING_*
    VkImageView color_view = nullptr;
    CHECK(fex_vkCreateImageView(dev, &ivci, nullptr, &color_view) == VK_SUCCESS);
    CHECK(color_view != nullptr);

    VkAttachmentDescription att{};
    att.format = VK_FORMAT_B8G8R8A8_UNORM;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    VkRenderPassCreateInfo rpci{};
    rpci.attachmentCount = 1u;
    rpci.pAttachments = &att;
    VkRenderPass rp = nullptr;
    CHECK(fex_vkCreateRenderPass(dev, &rpci, nullptr, &rp) == VK_SUCCESS);
    CHECK(rp != nullptr);

    VkFramebufferCreateInfo fbci{};
    fbci.renderPass = rp;
    fbci.attachmentCount = 1u;
    fbci.pAttachments = &color_view;
    fbci.width = 320u;
    fbci.height = 240u;
    fbci.layers = 1u;
    VkFramebuffer fb = nullptr;
    CHECK(fex_vkCreateFramebuffer(dev, &fbci, nullptr, &fb) == VK_SUCCESS);
    CHECK(fb != nullptr);

    fex_vkDestroyFramebuffer(dev, fb, nullptr);
    fex_vkDestroyRenderPass(dev, rp, nullptr);
    fex_vkDestroyImageView(dev, color_view, nullptr);
    fex_vkDestroyImage(dev, color_img, nullptr);
  }

  // Wave 75: Xlib WSI + DXVK v2.4.1 swapchain end-to-end check
  {
    CHECK(fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(phys, 0u, nullptr, 0ul) == VK_TRUE);
    VkXlibSurfaceCreateInfoKHR xlib_ci{};
    xlib_ci.window = 0x1234ul;
    VkSurfaceKHR xlib_surf = nullptr;
    CHECK(fex_vkCreateXlibSurfaceKHR(inst, &xlib_ci, nullptr, &xlib_surf) == VK_SUCCESS);
    CHECK(xlib_surf != nullptr);

    VkSurfaceCapabilitiesKHR caps{};
    CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, xlib_surf, &caps) == VK_SUCCESS);
    CHECK(caps.minImageCount <= 2u && caps.maxImageCount >= 8u);

    uint32_t fmt_count = 0u;
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, xlib_surf, &fmt_count, nullptr) == VK_SUCCESS);
    std::vector<VkSurfaceFormatKHR> fmts(fmt_count);
    CHECK(fex_vkGetPhysicalDeviceSurfaceFormatsKHR(phys, xlib_surf, &fmt_count, fmts.data()) == VK_SUCCESS);
    auto has_fmt = [&](uint32_t f) {
      for (const auto& sf : fmts) {
        if (sf.format == f) return true;
      }
      return false;
    };
    CHECK(has_fmt(VK_FORMAT_B8G8R8A8_UNORM));
    CHECK(has_fmt(VK_FORMAT_B8G8R8A8_SRGB));
    CHECK(has_fmt(37u)); // VK_FORMAT_R8G8B8A8_UNORM

    uint32_t pm_count = 0u;
    CHECK(fex_vkGetPhysicalDeviceSurfacePresentModesKHR(phys, xlib_surf, &pm_count, nullptr) == VK_SUCCESS);
    CHECK(pm_count >= 2u);

    VkSwapchainCreateInfoKHR sci{};
    sci.surface = xlib_surf;
    sci.minImageCount = 2u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = caps.currentExtent;
    VkSwapchainKHR sc = nullptr;
    CHECK(fex_vkCreateSwapchainKHR(dev, &sci, nullptr, &sc) == VK_SUCCESS);
    uint32_t img_idx = 0u;
    CHECK(fex_vkAcquireNextImageKHR(dev, sc, UINT64_MAX, nullptr, nullptr, &img_idx) == VK_SUCCESS);
    VkPresentInfoKHR pi{};
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;
    CHECK(fex_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS);

    fex_vkDestroySwapchainKHR(dev, sc, nullptr);
    fex_vkDestroySurfaceKHR(inst, xlib_surf, nullptr);
  }

  // Wave 76: ShaderModule, GraphicsPipelines, and QueueSubmit progress/error paths
  {
    const uint32_t spirv_words[4] = {0x07230203u, 0x00010000u, 0u, 0u};
    VkShaderModuleCreateInfo smci{};
    smci.codeSize = 0;
    smci.pCode = spirv_words;
    VkShaderModule bad_mod = nullptr;
    CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &bad_mod) == VK_ERROR_INITIALIZATION_FAILED);

    smci.codeSize = sizeof(spirv_words);
    VkShaderModule vs_mod = nullptr;
    CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &vs_mod) == VK_SUCCESS);
    CHECK(vs_mod != nullptr);

    VkPipelineShaderStageCreateInfo st{};
    st.stage = VK_SHADER_STAGE_VERTEX_BIT;
    st.module = vs_mod;
    VkGraphicsPipelineCreateInfo gpci{};
    gpci.stageCount = 1u;
    gpci.pStages = &st;
    VkPipeline gp = nullptr;
    CHECK(fex_vkCreateGraphicsPipelines(dev, nullptr, 1u, &gpci, nullptr, &gp) == VK_SUCCESS);
    CHECK(gp != nullptr);

    CHECK(fex_vkQueueSubmit(nullptr, 0u, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);

    fex_vkDestroyPipeline(dev, gp, nullptr);
    fex_vkDestroyShaderModule(dev, vs_mod, nullptr);
  }

  // Wave 77: Non-VK_SUCCESS error paths for CreateImage/CreateBuffer/AllocateMemory/RP/FB
  {
    VkImage bad_img = nullptr;
    VkBuffer bad_buf = nullptr;
    VkDeviceMemory bad_mem = nullptr;
    VkRenderPass bad_rp = nullptr;
    VkFramebuffer bad_fb = nullptr;
    CHECK(fex_vkCreateImage(dev, nullptr, nullptr, &bad_img) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateBuffer(dev, nullptr, nullptr, &bad_buf) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkAllocateMemory(dev, nullptr, nullptr, &bad_mem) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateRenderPass(nullptr, nullptr, nullptr, &bad_rp) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateFramebuffer(nullptr, nullptr, nullptr, &bad_fb) == VK_ERROR_INITIALIZATION_FAILED);
  }

  // Wave 79: TransformFeedback features/properties & depth linear filter for DXVK FL9_1
  {
    VkPhysicalDeviceTransformFeedbackFeaturesEXT tf_feat{};
    tf_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &tf_feat;
    fex_vkGetPhysicalDeviceFeatures2(phys, &f2);
    CHECK(tf_feat.transformFeedback == VK_TRUE);
    CHECK(tf_feat.geometryStreams == VK_TRUE);
    for (uint32_t idx : {15u, 16u, 17u, 27u, 30u, 31u, 32u, 54u}) {
      CHECK(f2.features.features[idx] == VK_TRUE);
    }

    VkPhysicalDeviceTransformFeedbackPropertiesEXT tf_prop{};
    tf_prop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &tf_prop;
    fex_vkGetPhysicalDeviceProperties2(phys, &p2);
    CHECK(tf_prop.maxTransformFeedbackStreams == 4u);
    CHECK(tf_prop.maxTransformFeedbackBuffers == 4u);
    CHECK(tf_prop.maxTransformFeedbackBufferSize == 0x10000000ULL);
    CHECK(tf_prop.maxTransformFeedbackStreamDataSize == 2048u);
    CHECK(tf_prop.maxTransformFeedbackBufferDataSize == 512u);
    CHECK(tf_prop.maxTransformFeedbackBufferDataStride == 2048u);
    CHECK(tf_prop.transformFeedbackQueries == VK_TRUE);
    CHECK(tf_prop.transformFeedbackStreamsLinesTriangles == VK_TRUE);
    CHECK(tf_prop.transformFeedbackRasterizationStreamSelect == VK_TRUE);
    CHECK(tf_prop.transformFeedbackDraw == VK_TRUE);

    VkFormatProperties dfp{};
    fex_vkGetPhysicalDeviceFormatProperties(phys, 126u, &dfp);
    CHECK((dfp.optimalTilingFeatures & 0xDE01u) == 0xDE01u);

    // Wave 80: SYNC2 sType == 1000314007u and Vulkan 1.3 shaderDemoteToHelperInvocation
    CHECK(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES == 1000314007u);
    VkPhysicalDeviceVulkan13Features f13_w80{};
    f13_w80.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceFeatures2 f2_w80{};
    f2_w80.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2_w80.pNext = &f13_w80;
    fex_vkGetPhysicalDeviceFeatures2(phys, &f2_w80);
    CHECK(f13_w80.shaderDemoteToHelperInvocation == VK_TRUE);
  }

  // Wave 81: 4 MiB chunked upload + -EBADF (-9) cross-worker context rebind & replay
  {
    constexpr VkDeviceSize kFourMiB = 4ull * 1024ull * 1024ull;
    VkBufferCreateInfo bci{};
    bci.size = kFourMiB;
    bci.usage = 0x1u;
    VkBuffer big_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &big_buf) == VK_SUCCESS);

    VkMemoryAllocateInfo mai{};
    mai.allocationSize = kFourMiB;
    VkDeviceMemory big_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai, nullptr, &big_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, big_buf, big_mem, 0u) == VK_SUCCESS);

    std::vector<uint8_t> payload(kFourMiB, 0x5Au);
    CHECK(fex_vkUploadMappedRange(dev, big_mem, 0u, kFourMiB, payload.data()) == VK_SUCCESS);

    const int prev_creates = mock.create_calls;
    mock.fail_next_submit_ebadf = 1;
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    CHECK(mock.create_calls == prev_creates + 1);

    fex_vkDestroyBuffer(dev, big_buf, nullptr);
    fex_vkFreeMemory(dev, big_mem, nullptr);
  }

  // Wave 82: Fence lifecycle (Create -> NOT_READY -> QueueSubmit -> SUCCESS -> WaitForFences)
  {
    VkFenceCreateInfo fci{};
    VkFence submit_fence = nullptr;
    CHECK(fex_vkCreateFence(dev, &fci, nullptr, &submit_fence) == VK_SUCCESS);
    CHECK(fex_vkGetFenceStatus(dev, submit_fence) == 1 /* VK_NOT_READY */);
    CHECK(fex_vkWaitForFences(dev, 1u, &submit_fence, VK_TRUE, 0ull) == VK_TIMEOUT);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, submit_fence) == VK_SUCCESS);
    CHECK(fex_vkGetFenceStatus(dev, submit_fence) == VK_SUCCESS);
    CHECK(fex_vkWaitForFences(dev, 1u, &submit_fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(fex_vkResetFences(dev, 1u, &submit_fence) == VK_SUCCESS);
    CHECK(fex_vkGetFenceStatus(dev, submit_fence) == 1 /* VK_NOT_READY */);
    fex_vkDestroyFence(dev, submit_fence, nullptr);
  }

  // Wave 83: Surface caps/formats/present modes + SwapchainImages -> Acquire -> Present
  {
    VkSurfaceCapabilitiesKHR caps{};
    CHECK(fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps) == VK_SUCCESS);
    CHECK(caps.minImageCount >= 2u && caps.maxImageCount >= 8u);
    CHECK((caps.supportedUsageFlags & 0x17u) == 0x17u); // COLOR_ATTACHMENT|TRANSFER_SRC|DST|SAMPLED

    VkSwapchainCreateInfoKHR sci{};
    sci.surface = surface;
    sci.minImageCount = 2u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = {640u, 480u};
    VkSwapchainKHR sc = nullptr;
    CHECK(fex_vkCreateSwapchainKHR(dev, &sci, nullptr, &sc) == VK_SUCCESS);

    uint32_t img_count = 0u;
    CHECK(fex_vkGetSwapchainImagesKHR(dev, sc, &img_count, nullptr) == VK_SUCCESS);
    CHECK(img_count >= 2u);
    std::vector<VkImage> sc_imgs(img_count);
    CHECK(fex_vkGetSwapchainImagesKHR(dev, sc, &img_count, sc_imgs.data()) == VK_SUCCESS);
    for (VkImage img : sc_imgs) {
      CHECK(img != nullptr);
    }

    uint32_t img_idx = 99u;
    CHECK(fex_vkAcquireNextImageKHR(dev, sc, UINT64_MAX, nullptr, nullptr, &img_idx) == VK_SUCCESS);
    CHECK(img_idx < img_count);

    VkPresentInfoKHR pi{};
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;
    CHECK(fex_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS);

    fex_vkDestroySwapchainKHR(dev, sc, nullptr);
  }

  // Wave 85: Signaled-fence WaitForFences fast-path + Swapchain/Present pResults
  {
    VkFenceCreateInfo fci_sig{};
    fci_sig.flags = 1u; // VK_FENCE_CREATE_SIGNALED_BIT
    VkFence f_sig = nullptr;
    VkFence f_unsig = nullptr;
    CHECK(fex_vkCreateFence(dev, &fci_sig, nullptr, &f_sig) == VK_SUCCESS);
    VkFenceCreateInfo fci_unsig{};
    CHECK(fex_vkCreateFence(dev, &fci_unsig, nullptr, &f_unsig) == VK_SUCCESS);

    CHECK(fex_vkWaitForFences(dev, 1u, &f_sig, VK_TRUE, UINT64_MAX) == VK_SUCCESS);
    VkFence pair[2] = {f_unsig, f_sig};
    CHECK(fex_vkWaitForFences(dev, 2u, pair, VK_FALSE, UINT64_MAX) == VK_SUCCESS);

    VkSwapchainCreateInfoKHR sci{};
    sci.surface = surface;
    sci.minImageCount = 2u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = {640u, 480u};
    VkSwapchainKHR sc = nullptr;
    CHECK(fex_vkCreateSwapchainKHR(dev, &sci, nullptr, &sc) == VK_SUCCESS);
    uint32_t idx = 0u;
    VkResult pres_res = VK_ERROR_INITIALIZATION_FAILED;
    VkPresentInfoKHR pi{};
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &idx;
    pi.pResults = &pres_res;
    CHECK(fex_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS);
    CHECK(pres_res == VK_SUCCESS);

    fex_vkDestroySwapchainKHR(dev, sc, nullptr);
    fex_vkDestroyFence(dev, f_sig, nullptr);
    fex_vkDestroyFence(dev, f_unsig, nullptr);
  }

  // Wave 87: Large timeout WaitSemaphores (no overflow) & VK_SEMAPHORE_WAIT_ANY_BIT
  {
    VkSemaphoreCreateInfo smci{};
    VkSemaphoreTypeCreateInfo tci{1000207002u /* VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO */,
                                  nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 5ull};
    smci.pNext = &tci;
    VkSemaphore sem_a = nullptr;
    VkSemaphore sem_b = nullptr;
    CHECK(fex_vkCreateSemaphore(dev, &smci, nullptr, &sem_a) == VK_SUCCESS);
    tci.initialValue = 1ull;
    CHECK(fex_vkCreateSemaphore(dev, &smci, nullptr, &sem_b) == VK_SUCCESS);

    VkSemaphore sems[2] = {sem_b, sem_a};
    uint64_t vals[2] = {10ull, 5ull};
    VkSemaphoreWaitInfo wi_any{1000207004u, nullptr, 1u /* VK_SEMAPHORE_WAIT_ANY_BIT */, 2u, sems, vals};
    CHECK(fex_vkWaitSemaphores(dev, &wi_any, 0ull) == VK_SUCCESS);
    CHECK(fex_vkWaitSemaphores(dev, &wi_any, 0x7FFFFFFFFFFFFFFFull) == VK_SUCCESS);

    uint64_t vals_unsat[2] = {10ull, 99ull};
    VkSemaphoreWaitInfo wi_unsat{1000207004u, nullptr, 1u, 2u, sems, vals_unsat};
    CHECK(fex_vkWaitSemaphores(dev, &wi_unsat, 0ull) == VK_TIMEOUT);

    fex_vkDestroySemaphore(dev, sem_a, nullptr);
    fex_vkDestroySemaphore(dev, sem_b, nullptr);
  }

  // Wave 88: Timeline semaphore wait before dev->mu avoids concurrent vkQueueSubmit deadlock
  {
    VkSemaphoreTypeCreateInfo tci{1000207002u, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0ull};
    VkSemaphoreCreateInfo smci{};
    smci.pNext = &tci;
    VkSemaphore tl_sem = nullptr;
    CHECK(fex_vkCreateSemaphore(dev, &smci, nullptr, &tl_sem) == VK_SUCCESS);

    VkResult waiter_rc = VK_ERROR_INITIALIZATION_FAILED;
    std::thread waiter([&] {
      uint64_t wait_val = 10ull;
      VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr,
                                       1u, &wait_val, 0u, nullptr};
      VkSubmitInfo si{};
      si.sType = 4u;
      si.pNext = &ts;
      si.waitSemaphoreCount = 1u;
      si.pWaitSemaphores = &tl_sem;
      waiter_rc = fex_vkQueueSubmit(queue, 1u, &si, nullptr);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    uint64_t sig_val = 10ull;
    VkTimelineSemaphoreSubmitInfo ts_sig{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr,
                                         0u, nullptr, 1u, &sig_val};
    VkSubmitInfo si_sig{};
    si_sig.sType = 4u;
    si_sig.pNext = &ts_sig;
    si_sig.signalSemaphoreCount = 1u;
    si_sig.pSignalSemaphores = &tl_sem;
    CHECK(fex_vkQueueSubmit(queue, 1u, &si_sig, nullptr) == VK_SUCCESS);

    waiter.join();
    CHECK(waiter_rc == VK_SUCCESS);
    fex_vkDestroySemaphore(dev, tl_sem, nullptr);
  }

  // Wave 90: fex_vkUploadMappedRange skips unbound memory and only uploads modified bound slices
  {
    auto count_upload_cmds = [&]() {
      size_t n = 0;
      for (const auto& cmd : mock.decoded) {
        if (cmd.type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
          ++n;
        }
      }
      return n;
    };

    constexpr VkDeviceSize kUnboundSize = 64ull * 1024ull;
    VkMemoryAllocateInfo mai_unbound{};
    mai_unbound.allocationSize = kUnboundSize;
    VkDeviceMemory unbound_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai_unbound, nullptr, &unbound_mem) == VK_SUCCESS);
    std::vector<uint8_t> unbound_payload(kUnboundSize, 0xA5u);
    const size_t uploads_before_unbound = count_upload_cmds();
    CHECK(fex_vkUploadMappedRange(dev, unbound_mem, 0u, kUnboundSize, unbound_payload.data()) ==
          VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    CHECK(count_upload_cmds() == uploads_before_unbound);
    fex_vkFreeMemory(dev, unbound_mem, nullptr);

    VkBufferCreateInfo bci_slice{};
    bci_slice.size = 256u;
    bci_slice.usage = 0x1u;
    VkBuffer buf_a = nullptr;
    VkBuffer buf_b = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci_slice, nullptr, &buf_a) == VK_SUCCESS);
    CHECK(fex_vkCreateBuffer(dev, &bci_slice, nullptr, &buf_b) == VK_SUCCESS);

    VkMemoryAllocateInfo mai_sliced{};
    mai_sliced.allocationSize = 4096u;
    VkDeviceMemory sliced_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai_sliced, nullptr, &sliced_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf_a, sliced_mem, 0u) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf_b, sliced_mem, 1024u) == VK_SUCCESS);

    std::vector<uint8_t> full_buf(4096u, 0u);
    std::memset(full_buf.data() + 16u, 0x11, 32u);
    std::memset(full_buf.data() + 1024u, 0x22, 32u);
    const size_t uploads_before_init = count_upload_cmds();
    CHECK(fex_vkUploadMappedRange(dev, sliced_mem, 0u, 4096u, full_buf.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    CHECK(count_upload_cmds() == uploads_before_init + 2u);

    // Identical data upload should emit zero buffer uploads.
    const size_t uploads_before_noop = count_upload_cmds();
    CHECK(fex_vkUploadMappedRange(dev, sliced_mem, 0u, 4096u, full_buf.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    CHECK(count_upload_cmds() == uploads_before_noop);

    // Mutate only buf_a's region; only buf_a should be uploaded.
    std::memset(full_buf.data() + 64u, 0x33, 16u);
    const size_t uploads_before_a = count_upload_cmds();
    CHECK(fex_vkUploadMappedRange(dev, sliced_mem, 0u, 4096u, full_buf.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    CHECK(count_upload_cmds() == uploads_before_a + 1u);

    // Verify mapped shadow/host backing data integrity for both slices.
    void* mapped_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev, sliced_mem, 0u, 4096u, 0u, &mapped_ptr) == VK_SUCCESS);
    CHECK(std::memcmp(mapped_ptr, full_buf.data(), 256u) == 0);
    CHECK(std::memcmp(static_cast<const uint8_t*>(mapped_ptr) + 1024u, full_buf.data() + 1024u,
                      256u) == 0);
    fex_vkUnmapMemory(dev, sliced_mem);

    fex_vkDestroyBuffer(dev, buf_a, nullptr);
    fex_vkDestroyBuffer(dev, buf_b, nullptr);
    fex_vkFreeMemory(dev, sliced_mem, nullptr);
  }

  // Wave 113: fex_vkUploadMappedRange coalesces 4 KiB dirty pages instead of re-uploading 256 KiB
  {
    auto collect_uploads_from = [&](size_t start_idx) {
      std::vector<DecodedVkCmd> out;
      for (size_t idx = start_idx; idx < mock.decoded.size(); ++idx) {
        if (mock.decoded[idx].type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
          out.push_back(mock.decoded[idx]);
        }
      }
      return out;
    };

    constexpr VkDeviceSize kBigSize = 256ull * 1024ull;
    VkBufferCreateInfo bci_big{};
    bci_big.size = kBigSize;
    bci_big.usage = 0x1u;
    VkBuffer buf_big = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci_big, nullptr, &buf_big) == VK_SUCCESS);

    VkMemoryAllocateInfo mai_big{};
    mai_big.allocationSize = kBigSize;
    VkDeviceMemory big_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai_big, nullptr, &big_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf_big, big_mem, 0u) == VK_SUCCESS);

    std::vector<uint8_t> big_buf(kBigSize, 0u);
    std::memset(big_buf.data(), 0x5A, 64u);
    const size_t idx0 = mock.decoded.size();
    CHECK(fex_vkUploadMappedRange(dev, big_mem, 0u, kBigSize, big_buf.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    auto u0 = collect_uploads_from(idx0);
    CHECK(u0.size() == 1u);
    CHECK(u0[0].u64_2 == 0u);
    CHECK(u0[0].u64_3 == 4096u);

    std::memset(big_buf.data() + 131072u, 0x7B, 16u);
    const size_t idx1 = mock.decoded.size();
    CHECK(fex_vkUploadMappedRange(dev, big_mem, 0u, kBigSize, big_buf.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);
    auto u1 = collect_uploads_from(idx1);
    CHECK(u1.size() == 1u);
    CHECK(u1[0].w0 == u0[0].w0);
    CHECK(u1[0].u64_2 == 131072u);
    CHECK(u1[0].u64_3 == 4096u);

    fex_vkDestroyBuffer(dev, buf_big, nullptr);
    fex_vkFreeMemory(dev, big_mem, nullptr);
  }

  // Wave 114: pSpecializationInfo emits FEX_GPU_VK_CMD_SET_SPEC_CONSTANTS with exact staging entries
  {
    const uint32_t spirv_dummy[4] = {0x07230203u, 0x00010000u, 0u, 1u};
    VkShaderModuleCreateInfo smci{};
    smci.codeSize = sizeof(spirv_dummy);
    smci.pCode = spirv_dummy;
    VkShaderModule vs_mod = nullptr;
    VkShaderModule fs_mod = nullptr;
    CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &vs_mod) == VK_SUCCESS);
    CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &fs_mod) == VK_SUCCESS);

    const uint32_t spec_data[2] = {1u, 0x00E00000u};
    const VkSpecializationMapEntry spec_entries[2] = {
        {12u, 0u, sizeof(uint32_t)},
        {1u, 4u, sizeof(uint32_t)},
    };
    VkSpecializationInfo spec_info{};
    spec_info.mapEntryCount = 2u;
    spec_info.pMapEntries = spec_entries;
    spec_info.dataSize = sizeof(spec_data);
    spec_info.pData = spec_data;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].stage = 0x01u; // VK_SHADER_STAGE_VERTEX_BIT
    stages[0].module = vs_mod;
    stages[0].pName = "main";
    stages[1].stage = 0x10u; // VK_SHADER_STAGE_FRAGMENT_BIT
    stages[1].module = fs_mod;
    stages[1].pName = "main";
    stages[1].pSpecializationInfo = &spec_info;

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.stageCount = 2u;
    gpci.pStages = stages;
    VkPipeline pipe = nullptr;
    const size_t idx_spec = mock.decoded.size();
    CHECK(fex_vkCreateGraphicsPipelines(dev, nullptr, 1u, &gpci, nullptr, &pipe) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(queue, 0u, nullptr, nullptr) == VK_SUCCESS);

    bool saw_spec_cmd = false;
    for (size_t idx = idx_spec; idx < mock.decoded.size(); ++idx) {
      if (mock.decoded[idx].type == FEX_GPU_VK_CMD_SET_SPEC_CONSTANTS) {
        saw_spec_cmd = true;
        const uint32_t st_off = mock.decoded[idx].w1;
        const uint32_t entry_count = static_cast<uint32_t>(mock.decoded[idx].u64_2 & 0xffffffffu);
        CHECK(entry_count == 2u);
        uint32_t words[8]{};
        std::memcpy(words, mock.staging + st_off, sizeof(words));
        CHECK(words[0] == 0x10u);
        CHECK(words[1] == 12u);
        CHECK(words[2] == 4u);
        CHECK(words[3] == 1u);
        CHECK(words[4] == 0x10u);
        CHECK(words[5] == 1u);
        CHECK(words[6] == 4u);
        CHECK(words[7] == 0x00E00000u);
      }
    }
    CHECK(saw_spec_cmd);
    fex_vkDestroyShaderModule(dev, vs_mod, nullptr);
    fex_vkDestroyShaderModule(dev, fs_mod, nullptr);
  }

  {
    VkFenceCreateInfo ci{};
    ci.sType = 8; // VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
    ci.flags = 0;
    VkFence fence_unsignaled = nullptr;
    CHECK(fex_vkCreateFence(dev, &ci, nullptr, &fence_unsignaled) == 0);
    CHECK(fence_unsignaled != nullptr);
    CHECK(fex_vkGetFenceStatus(dev, fence_unsignaled) == 1); // VK_NOT_READY
    CHECK(fex_vkWaitForFences(dev, 1, &fence_unsignaled, 1, 0) == 2); // VK_TIMEOUT

    ci.flags = 1; // VK_FENCE_CREATE_SIGNALED_BIT
    VkFence fence_signaled = nullptr;
    CHECK(fex_vkCreateFence(dev, &ci, nullptr, &fence_signaled) == 0);
    CHECK(fence_signaled != nullptr);
    CHECK(fex_vkGetFenceStatus(dev, fence_signaled) == 0); // VK_SUCCESS
    CHECK(fex_vkWaitForFences(dev, 1, &fence_signaled, 1, 0) == 0); // VK_SUCCESS

    CHECK(fex_vkResetFences(dev, 1, &fence_signaled) == 0);
    CHECK(fex_vkGetFenceStatus(dev, fence_signaled) == 1); // VK_NOT_READY
    CHECK(fex_vkWaitForFences(dev, 1, &fence_signaled, 1, 0) == 2); // VK_TIMEOUT

    fex_vkDestroyFence(dev, fence_unsignaled, nullptr);
    fex_vkDestroyFence(dev, fence_signaled, nullptr);
  }

  {
    // Wave 97: waitAll=false wakes immediately when second fence signals, and finite timeout uses single deadline.
    VkFenceCreateInfo ci{};
    ci.sType = 8;
    ci.flags = 0;
    VkFence f0 = nullptr;
    VkFence f1 = nullptr;
    CHECK(fex_vkCreateFence(dev, &ci, nullptr, &f0) == 0);
    CHECK(fex_vkCreateFence(dev, &ci, nullptr, &f1) == 0);

    const VkFence fences[2] = {f0, f1};
    std::thread signaler([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      CHECK(fex_vkQueueSubmit(queue, 0, nullptr, f1) == 0);
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(fex_vkWaitForFences(dev, 2, fences, 0 /* waitAll=false */, 1000000000ull) == 0);
    const auto elapsed_wait_any =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    signaler.join();
    CHECK(elapsed_wait_any < 500);
    CHECK(fex_vkGetFenceStatus(dev, f0) == 1);
    CHECK(fex_vkGetFenceStatus(dev, f1) == 0);

    CHECK(fex_vkResetFences(dev, 1, &f1) == 0);
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(fex_vkWaitForFences(dev, 2, fences, 0 /* waitAll=false */, 40000000ull) == 2); // VK_TIMEOUT
    const auto elapsed_timeout =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count();
    CHECK(elapsed_timeout < 150);

    fex_vkDestroyFence(dev, f0, nullptr);
    fex_vkDestroyFence(dev, f1, nullptr);
  }

  {
    // Wave 110: fex_vkCmdBindVertexBuffers2 forwards pStrides via FEX_GPU_VK_CMD_SET_EXTENDED_DYNAMIC_STATE (kind=7).
    const size_t before_decoded = mock.decoded.size();
    VkCommandPool pool = nullptr;
    VkCommandBuffer cmd = nullptr;
    VkCommandPoolCreateInfo pool_ci{39u, nullptr, 0u, 0u};
    CHECK(fex_vkCreateCommandPool(dev, &pool_ci, nullptr, &pool) == 0);
    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = 40u;
    alloc_info.commandPool = pool;
    alloc_info.commandBufferCount = 1u;
    CHECK(fex_vkAllocateCommandBuffers(dev, &alloc_info, &cmd) == 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = 42u;
    CHECK(fex_vkBeginCommandBuffer(cmd, &begin_info) == 0);

    VkBufferCreateInfo bci{};
    bci.sType = 12u;
    bci.size = 256u;
    bci.usage = 0x80u;
    VkBuffer vbo = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &vbo) == 0);
    const VkDeviceSize off = 0u;
    const VkDeviceSize sz = 256u;
    const VkDeviceSize stride = 20u;
    fex_vkCmdBindVertexBuffers2(cmd, 0u, 1u, &vbo, &off, &sz, &stride);
    CHECK(fex_vkEndCommandBuffer(cmd) == 0);
    VkSubmitInfo sub{0, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    CHECK(fex_vkQueueSubmit(queue, 1u, &sub, nullptr) == 0);

    bool saw_stride = false;
    for (size_t i = before_decoded; i < mock.decoded.size(); ++i) {
      const auto& c = mock.decoded[i];
      if (c.type == FEX_GPU_VK_CMD_SET_EXTENDED_DYNAMIC_STATE &&
          c.w0 == 7u && c.w1 == 0u) {
        saw_stride = true;
      }
    }
    CHECK(saw_stride);
    fex_vkDestroyBuffer(dev, vbo, nullptr);
    fex_vkFreeCommandBuffers(dev, pool, 1u, &cmd);
    fex_vkDestroyCommandPool(dev, pool, nullptr);
  }

  {
    // Wave 114b: guest 4 KiB dirty-page diffing & contiguous run coalescing
    constexpr size_t kLargeSize = 16u * 1024u * 1024u;
    std::vector<uint8_t> guest(kLargeSize, 0u);
    std::vector<uint8_t> shadow(kLargeSize, 0u);
    struct Run {
      size_t off;
      size_t sz;
    };
    std::vector<Run> runs;
    uint32_t dirty_pages = 0;
    uint32_t upload_calls = 0;

    // 1. Clean 16 MiB buffer produces 0 uploads
    uint64_t bytes = FlushDirtyPageRuns4K(
        guest.data(), shadow.data(), kLargeSize,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return true;
        },
        &dirty_pages, &upload_calls);
    CHECK(bytes == 0u);
    CHECK(dirty_pages == 0u);
    CHECK(upload_calls == 0u);
    CHECK(runs.empty());

    // 2. Single dirty byte in page 2 uploads only [8192, 12288)
    guest[8192u + 123u] = 0xABu;
    bytes = FlushDirtyPageRuns4K(
        guest.data(), shadow.data(), kLargeSize,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return true;
        },
        &dirty_pages, &upload_calls);
    CHECK(bytes == 4096u);
    CHECK(dirty_pages == 1u);
    CHECK(upload_calls == 1u);
    CHECK(runs.size() == 1u);
    CHECK(runs[0].off == 8192u && runs[0].sz == 4096u);

    // 3. Re-flush without further edits uploads 0 bytes
    runs.clear();
    bytes = FlushDirtyPageRuns4K(
        guest.data(), shadow.data(), kLargeSize,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return true;
        },
        &dirty_pages, &upload_calls);
    CHECK(bytes == 0u);
    CHECK(dirty_pages == 0u);
    CHECK(upload_calls == 0u);
    CHECK(runs.empty());

    // 4. Coalesce 3 contiguous pages + separate trailing partial page
    constexpr size_t kPartialSize = 33000u; // 8 * 4096 + 232
    std::vector<uint8_t> g2(kPartialSize, 0u);
    std::vector<uint8_t> s2(kPartialSize, 0u);
    g2[16384u] = 1u;
    g2[20480u + 10u] = 2u;
    g2[24576u + 4095u] = 3u;
    g2[32900u] = 4u;
    runs.clear();
    bytes = FlushDirtyPageRuns4K(
        g2.data(), s2.data(), kPartialSize,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return true;
        },
        &dirty_pages, &upload_calls);
    CHECK(dirty_pages == 4u);
    CHECK(upload_calls == 2u);
    CHECK(bytes == 12288u + 232u);
    CHECK(runs.size() == 2u);
    CHECK(runs[0].off == 16384u && runs[0].sz == 12288u);
    CHECK(runs[1].off == 32768u && runs[1].sz == 232u);

    // 5. Failed upload leaves shadow dirty for retry
    g2[0u] = 0x55u;
    runs.clear();
    bytes = FlushDirtyPageRuns4K(
        g2.data(), s2.data(), kPartialSize,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return false;
        },
        &dirty_pages, &upload_calls);
    CHECK(bytes == 0u);
    CHECK(dirty_pages == 1u);
    CHECK(upload_calls == 1u);
    CHECK(s2[0u] == 0u);
  }

  fex_vkDestroyDevice(dev, nullptr);
  CHECK(mock.destroy_calls == 1);

  {
    // Wave 115: fex_vkDestroyDevice unblocks any active infinite fex_vkWaitForFences waiter cleanly
    VkDevice dev2 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev2) == VK_SUCCESS && dev2 != nullptr);
    VkFenceCreateInfo fci{};
    fci.sType = 8;
    fci.flags = 0;
    VkFence f_hang = nullptr;
    CHECK(fex_vkCreateFence(dev2, &fci, nullptr, &f_hang) == VK_SUCCESS && f_hang != nullptr);

    VkResult wait_rc = VK_SUCCESS;
    std::thread waiter([&]() {
      wait_rc = fex_vkWaitForFences(dev2, 1, &f_hang, 1, UINT64_MAX);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const auto t0 = std::chrono::steady_clock::now();
    fex_vkDestroyDevice(dev2, nullptr);
    waiter.join();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(wait_rc == -4 /* VK_ERROR_DEVICE_LOST */);
    CHECK(elapsed_ms < 200);
    CHECK(mock.destroy_calls == 2);
    fex_vkDestroyFence(nullptr, f_hang, nullptr);
  }

  {
    // Wave 116: fex_vkCreateSampler forwards unnormalizedCoordinates in hdr.flags bit 0
    VkDevice dev3 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev3) == VK_SUCCESS && dev3 != nullptr);
    mock.decoded.clear();
    VkSamplerCreateInfo sci{};
    sci.sType = 31;
    sci.magFilter = 0;
    sci.minFilter = 0;
    sci.addressModeU = 2;
    sci.addressModeV = 2;
    sci.unnormalizedCoordinates = 1;
    VkSampler smp_unnorm = nullptr;
    CHECK(fex_vkCreateSampler(dev3, &sci, nullptr, &smp_unnorm) == VK_SUCCESS && smp_unnorm != nullptr);
    sci.unnormalizedCoordinates = 0;
    VkSampler smp_norm = nullptr;
    CHECK(fex_vkCreateSampler(dev3, &sci, nullptr, &smp_norm) == VK_SUCCESS && smp_norm != nullptr);
    CHECK(fex_vkDeviceWaitIdle(dev3) == VK_SUCCESS);

    std::vector<uint16_t> sampler_flags;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_CREATE_SAMPLER) {
        sampler_flags.push_back(c.flags);
      }
    }
    CHECK(sampler_flags.size() == 2u);
    CHECK(sampler_flags[0] == 1u);
    CHECK(sampler_flags[1] == 0u);
    fex_vkDestroySampler(dev3, smp_unnorm, nullptr);
    fex_vkDestroySampler(dev3, smp_norm, nullptr);
    fex_vkDestroyDevice(dev3, nullptr);
  }

  {
    // Wave 116: D3D11 DXVK 2.4.1 vkCmdFillBuffer, vkCmdBindIndexBuffer2KHR, vkCmdUpdateBuffer, vkCmdDrawIndexed
    VkDevice dev4 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev4) == VK_SUCCESS && dev4 != nullptr);
    VkQueue q4 = nullptr;
    fex_vkGetDeviceQueue(dev4, 0u, 0u, &q4);
    CHECK(q4 != nullptr);

    using PFN_FillBuffer = void (*)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
    using PFN_BindIndex2 = void (*)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
    auto pfn_fill = reinterpret_cast<PFN_FillBuffer>(fex_vkGetDeviceProcAddr(dev4, "vkCmdFillBuffer"));
    auto pfn_bind_idx2 = reinterpret_cast<PFN_BindIndex2>(fex_vkGetDeviceProcAddr(dev4, "vkCmdBindIndexBuffer2KHR"));
    CHECK(pfn_fill != nullptr);
    CHECK(pfn_bind_idx2 != nullptr);

    VkBufferCreateInfo bci{};
    bci.size = 64u;
    bci.usage = 0x80u | 0x40u;
    VkBuffer buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev4, &bci, nullptr, &buf) == VK_SUCCESS && buf != nullptr);

    VkCommandPool pool = nullptr;
    VkCommandPoolCreateInfo cpci{0, nullptr, 0, 0};
    CHECK(fex_vkCreateCommandPool(dev4, &cpci, nullptr, &pool) == VK_SUCCESS && pool != nullptr);
    VkCommandBuffer cmd = nullptr;
    VkCommandBufferAllocateInfo cbai{0, nullptr, pool, 0, 1};
    CHECK(fex_vkAllocateCommandBuffers(dev4, &cbai, &cmd) == VK_SUCCESS && cmd != nullptr);

    mock.decoded.clear();
    VkCommandBufferBeginInfo cbbi{0, nullptr, 0, nullptr};
    CHECK(fex_vkBeginCommandBuffer(cmd, &cbbi) == VK_SUCCESS);
    pfn_fill(cmd, buf, 16u, VK_WHOLE_SIZE, 0xDEADBEEFu);
    const uint32_t upd[2] = {0x11223344u, 0x55667788u};
    fex_vkCmdUpdateBuffer(cmd, buf, 0u, sizeof(upd), upd);
    pfn_bind_idx2(cmd, buf, 8u, 56u, 0u /* UINT16 */);
    fex_vkCmdDrawIndexed(cmd, 6u, 2u, 1u, -3, 4u);
    CHECK(fex_vkEndCommandBuffer(cmd) == VK_SUCCESS);
    VkSubmitInfo sub{0, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    CHECK(fex_vkQueueSubmit(q4, 1u, &sub, nullptr) == VK_SUCCESS);

    uint32_t upload_count = 0u;
    bool saw_fill_16 = false;
    bool saw_upd_0 = false;
    bool saw_bind_idx = false;
    bool saw_draw_idx = false;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
        ++upload_count;
        if (c.u64_2 == 16u && c.u64_3 == 48u) {
          saw_fill_16 = true;
        } else if (c.u64_2 == 0u && c.u64_3 == 8u) {
          saw_upd_0 = true;
        }
      } else if (c.type == FEX_GPU_VK_CMD_BIND_INDEX_BUFFER) {
        saw_bind_idx = true;
      } else if (c.type == FEX_GPU_VK_CMD_DRAW_INDEXED && c.w0 == 6u && c.w1 == 2u) {
        saw_draw_idx = true;
      }
    }
    CHECK(upload_count == 2u);
    CHECK(saw_fill_16);
    CHECK(saw_upd_0);
    CHECK(saw_bind_idx);
    CHECK(saw_draw_idx);

    fex_vkFreeCommandBuffers(dev4, pool, 1u, &cmd);
    fex_vkDestroyCommandPool(dev4, pool, nullptr);
    fex_vkDestroyBuffer(dev4, buf, nullptr);
    fex_vkDestroyDevice(dev4, nullptr);
  }

  {
    // Wave 116d: vkCmdBlitImage filter/region validation and vkCmdClearColorImage subresource range checks
    VkDevice dev5 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev5) == VK_SUCCESS && dev5 != nullptr);
    VkQueue q5 = nullptr;
    fex_vkGetDeviceQueue(dev5, 0u, 0u, &q5);
    CHECK(q5 != nullptr);

    VkImageCreateInfo ici5{0, nullptr, 0, 1, 37 /* R8G8B8A8_UNORM */, {64, 64, 1}, 1, 1, 1, 0, 0x16u, 0, 0, nullptr, 0};
    VkImage src_img = nullptr;
    VkImage dst_img = nullptr;
    CHECK(fex_vkCreateImage(dev5, &ici5, nullptr, &src_img) == VK_SUCCESS && src_img != nullptr);
    CHECK(fex_vkCreateImage(dev5, &ici5, nullptr, &dst_img) == VK_SUCCESS && dst_img != nullptr);

    VkCommandPool pool5 = nullptr;
    VkCommandPoolCreateInfo cpci5{0, nullptr, 0, 0};
    CHECK(fex_vkCreateCommandPool(dev5, &cpci5, nullptr, &pool5) == VK_SUCCESS && pool5 != nullptr);
    VkCommandBuffer cmd5 = nullptr;
    VkCommandBufferAllocateInfo cbai5{0, nullptr, pool5, 0, 1};
    CHECK(fex_vkAllocateCommandBuffers(dev5, &cbai5, &cmd5) == VK_SUCCESS && cmd5 != nullptr);

    mock.decoded.clear();
    VkCommandBufferBeginInfo cbbi5{0, nullptr, 0, nullptr};
    CHECK(fex_vkBeginCommandBuffer(cmd5, &cbbi5) == VK_SUCCESS);

    // Invalid filter (999) and null image must be ignored
    VkImageBlit valid_blit{{0x1u, 0, 0, 1}, {{0, 0, 0}, {32, 32, 1}},
                           {0x1u, 0, 0, 1}, {{0, 64, 0}, {64, 0, 1}}};
    fex_vkCmdBlitImage(cmd5, src_img, 0, dst_img, 0, 1, &valid_blit, 999u);
    fex_vkCmdBlitImage(cmd5, nullptr, 0, dst_img, 0, 1, &valid_blit, 1u);

    // Degenerate (zero-area) and zero-layerCount regions skipped, valid flipped/clamped region emitted
    VkImageBlit blits[3] = {
        {{0x1u, 0, 0, 0}, {{0, 0, 0}, {16, 16, 1}}, {0x1u, 0, 0, 1}, {{0, 0, 0}, {16, 16, 1}}},
        {{0x1u, 0, 0, 1}, {{10, 10, 0}, {10, 20, 1}}, {0x1u, 0, 0, 1}, {{0, 0, 0}, {16, 16, 1}}},
        {{0x1u, 0, 0, 1}, {{-4, 0, 0}, {99, 32, 1}}, {0x1u, 0, 0, 1}, {{0, 64, 0}, {64, 0, 1}}},
    };
    fex_vkCmdBlitImage(cmd5, src_img, 0, dst_img, 0, 3, blits, 1u);

    // ClearColorImage: non-color aspect, zero levelCount/layerCount, and null image skipped; REMAINING_* normalized
    VkClearColorValue cval{{0.25f, 0.5f, 0.75f, 1.0f}};
    VkImageSubresourceRange ranges[4] = {
        {0x2u /* DEPTH */, 0u, 1u, 0u, 1u},
        {0x1u, 0u, 0u, 0u, 1u},
        {0x1u, 0u, 1u, 0u, 0u},
        {0x1u, 0u, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu},
    };
    fex_vkCmdClearColorImage(cmd5, nullptr, 0u, &cval, 1u, &ranges[3]);
    fex_vkCmdClearColorImage(cmd5, dst_img, 0u, &cval, 4u, ranges);

    CHECK(fex_vkEndCommandBuffer(cmd5) == VK_SUCCESS);
    VkSubmitInfo sub5{0, nullptr, 0, nullptr, nullptr, 1, &cmd5, 0, nullptr};
    CHECK(fex_vkQueueSubmit(q5, 1u, &sub5, nullptr) == VK_SUCCESS);

    uint32_t blit_count = 0u;
    uint32_t clear_count = 0u;
    bool saw_linear_blit = false;
    bool saw_normalized_clear = false;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_BLIT_IMAGE) {
        ++blit_count;
        if (c.flags == FEX_GPU_VK_BLIT_FILTER_LINEAR) {
          saw_linear_blit = true;
        }
      } else if (c.type == FEX_GPU_VK_CMD_CLEAR_COLOR_IMAGE) {
        ++clear_count;
        if (c.flags == 1u) {
          saw_normalized_clear = true;
        }
      }
    }
    CHECK(blit_count == 1u);
    CHECK(saw_linear_blit);
    CHECK(clear_count == 1u);
    CHECK(saw_normalized_clear);

    fex_vkFreeCommandBuffers(dev5, pool5, 1u, &cmd5);
    fex_vkDestroyCommandPool(dev5, pool5, nullptr);
    fex_vkDestroyImage(dev5, src_img, nullptr);
    fex_vkDestroyImage(dev5, dst_img, nullptr);
    fex_vkDestroyDevice(dev5, nullptr);
  }

  {
    // Wave 117: fex_vkDestroyDevice drains & unblocks both fex_vkWaitSemaphores (wait_all) and fex_vkWaitForFences cleanly
    VkDevice dev6 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev6) == VK_SUCCESS && dev6 != nullptr);

    VkSemaphoreTypeCreateInfo stci{};
    stci.sType = 1000207002u; // VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO
    stci.semaphoreType = 1u;  // VK_SEMAPHORE_TYPE_TIMELINE
    stci.initialValue = 0ull;
    VkSemaphoreCreateInfo sci{0, &stci, 0};
    VkSemaphore sem6 = nullptr;
    CHECK(fex_vkCreateSemaphore(dev6, &sci, nullptr, &sem6) == VK_SUCCESS && sem6 != nullptr);

    VkFenceCreateInfo fci{};
    fci.sType = 8;
    VkFence fence6 = nullptr;
    CHECK(fex_vkCreateFence(dev6, &fci, nullptr, &fence6) == VK_SUCCESS && fence6 != nullptr);

    VkResult sem_wait_rc = VK_SUCCESS;
    VkResult fence_wait_rc = VK_SUCCESS;
    const uint64_t target_val = 1ull;
    VkSemaphoreWaitInfo swi{0, nullptr, 0u /* wait_all */, 1u, &sem6, &target_val};

    std::thread sem_waiter([&]() {
      sem_wait_rc = fex_vkWaitSemaphores(dev6, &swi, UINT64_MAX);
    });
    std::thread fence_waiter([&]() {
      fence_wait_rc = fex_vkWaitForFences(dev6, 1u, &fence6, 1u, UINT64_MAX);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const auto t0 = std::chrono::steady_clock::now();
    fex_vkDestroyDevice(dev6, nullptr);
    sem_waiter.join();
    fence_waiter.join();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    CHECK(sem_wait_rc == -4 /* VK_ERROR_DEVICE_LOST */);
    CHECK(fence_wait_rc == -4 /* VK_ERROR_DEVICE_LOST */);
    CHECK(elapsed_ms < 250);
    fex_vkDestroySemaphore(nullptr, sem6, nullptr);
    fex_vkDestroyFence(nullptr, fence6, nullptr);
  }

  {
    // Wave 118: multi-descriptor UpdateDescriptorSets, dynamic offset BindDescriptorSets, multi-att blend, ClearAttachments validation
    VkDevice dev7 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev7) == VK_SUCCESS && dev7 != nullptr);
    VkQueue q7 = nullptr;
    fex_vkGetDeviceQueue(dev7, 0u, 0u, &q7);

    VkBufferCreateInfo bci7{};
    bci7.size = 512u;
    bci7.usage = 0x10u; // UNIFORM_BUFFER
    VkBuffer ubo7 = nullptr;
    CHECK(fex_vkCreateBuffer(dev7, &bci7, nullptr, &ubo7) == VK_SUCCESS && ubo7 != nullptr);

    VkDescriptorSetLayoutBinding dslb7{1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2u, 0x11u, nullptr};
    VkDescriptorSetLayoutCreateInfo dslci7{0, nullptr, 0, 1u, &dslb7};
    VkDescriptorSetLayout dsl7 = nullptr;
    CHECK(fex_vkCreateDescriptorSetLayout(dev7, &dslci7, nullptr, &dsl7) == VK_SUCCESS);

    VkDescriptorPoolSize dps7{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4u};
    VkDescriptorPoolCreateInfo dpci7{0, nullptr, 0, 2u, 1u, &dps7};
    VkDescriptorPool dpool7 = nullptr;
    CHECK(fex_vkCreateDescriptorPool(dev7, &dpci7, nullptr, &dpool7) == VK_SUCCESS);

    VkDescriptorSetAllocateInfo dsai7{0, nullptr, dpool7, 1u, &dsl7};
    VkDescriptorSet dset7 = nullptr;
    CHECK(fex_vkAllocateDescriptorSets(dev7, &dsai7, &dset7) == VK_SUCCESS && dset7 != nullptr);

    mock.decoded.clear();
    VkDescriptorBufferInfo binfo7[2] = {{ubo7, 0u, 256u}, {ubo7, 256u, 256u}};
    VkWriteDescriptorSet wds7{0, nullptr, dset7, 1u, 0u, 2u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, binfo7, nullptr};
    fex_vkUpdateDescriptorSets(dev7, 1u, &wds7, 0u, nullptr);

    // Graphics pipeline with attachment[1].blendEnable == 1
    const uint32_t spirv7[4] = {0x07230203u, 0x00010000u, 0u, 1u};
    VkShaderModuleCreateInfo smci7{0, nullptr, 0, sizeof(spirv7), spirv7};
    VkShaderModule vs7 = nullptr, fs7 = nullptr;
    CHECK(fex_vkCreateShaderModule(dev7, &smci7, nullptr, &vs7) == VK_SUCCESS);
    CHECK(fex_vkCreateShaderModule(dev7, &smci7, nullptr, &fs7) == VK_SUCCESS);
    VkPipelineLayoutCreateInfo plci7{0, nullptr, 0, 1u, &dsl7, 0u, nullptr};
    VkPipelineLayout pl7 = nullptr;
    CHECK(fex_vkCreatePipelineLayout(dev7, &plci7, nullptr, &pl7) == VK_SUCCESS);
    VkRenderPassCreateInfo rpci7{0, nullptr, 0, 0, nullptr, 0, nullptr, 0, nullptr};
    VkRenderPass rp7 = nullptr;
    CHECK(fex_vkCreateRenderPass(dev7, &rpci7, nullptr, &rp7) == VK_SUCCESS);

    VkPipelineShaderStageCreateInfo st7[2] = {
        {0, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs7, "main", nullptr},
        {0, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs7, "main", nullptr},
    };
    VkPipelineColorBlendAttachmentState cb_atts7[2] = {
        {0, 0, 0, 0, 0, 0, 0, 0xFu},
        {1, 1, 0, 0, 1, 0, 0, 0xFu},
    };
    VkPipelineColorBlendStateCreateInfo cb7{0, nullptr, 0, 0, 0, 2u, cb_atts7, {0, 0, 0, 0}};
    VkPipelineDepthStencilStateCreateInfo ds7{0, nullptr, 0, 1u, 1u, 1u, 0, 0, {}, {}, 0.0f, 1.0f};
    VkGraphicsPipelineCreateInfo gpci7{0, nullptr, 0, 2u, st7, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &ds7, &cb7, nullptr, pl7, rp7, 0u, nullptr, -1};
    VkPipeline pipe7 = nullptr;
    CHECK(fex_vkCreateGraphicsPipelines(dev7, nullptr, 1u, &gpci7, nullptr, &pipe7) == VK_SUCCESS);

    VkCommandPool pool7 = nullptr;
    VkCommandPoolCreateInfo cpci7{0, nullptr, 0, 0};
    CHECK(fex_vkCreateCommandPool(dev7, &cpci7, nullptr, &pool7) == VK_SUCCESS);
    VkCommandBuffer cmd7 = nullptr;
    VkCommandBufferAllocateInfo cbai7{0, nullptr, pool7, 0, 1};
    CHECK(fex_vkAllocateCommandBuffers(dev7, &cbai7, &cmd7) == VK_SUCCESS);

    VkCommandBufferBeginInfo cbbi7{0, nullptr, 0, nullptr};
    CHECK(fex_vkBeginCommandBuffer(cmd7, &cbbi7) == VK_SUCCESS);
    const uint32_t dyn_off7 = 256u;
    fex_vkCmdBindDescriptorSets(cmd7, VK_PIPELINE_BIND_POINT_GRAPHICS, pl7, 0u, 1u, &dset7, 1u, &dyn_off7);
    VkClearAttachment clr_atts7[2] = {
        {0u /* invalid zero aspect */, 0u, {{1.0f, 0.0f, 0.0f, 1.0f}}},
        {0x1u /* COLOR */, 0u, {{0.1f, 0.2f, 0.3f, 1.0f}}},
    };
    VkClearRect clr_rects7[2] = {
        {{{0, 0}, {0, 16}}, 0u, 1u}, // zero width
        {{{0, 0}, {32, 32}}, 0u, 1u},
    };
    fex_vkCmdClearAttachments(cmd7, 2u, clr_atts7, 2u, clr_rects7);
    fex_vkCmdDraw(cmd7, 3u, 1u, 0u, 0u);
    CHECK(fex_vkEndCommandBuffer(cmd7) == VK_SUCCESS);
    VkSubmitInfo sub7{0, nullptr, 0, nullptr, nullptr, 1, &cmd7, 0, nullptr};
    CHECK(fex_vkQueueSubmit(q7, 1u, &sub7, nullptr) == VK_SUCCESS);

    uint32_t bind_group_creates = 0u;
    bool saw_dyn_bind = false;
    bool saw_blend_pipe = false;
    uint32_t clear_att_count = 0u;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP && c.w0 != 0u) {
        ++bind_group_creates;
      } else if (c.type == FEX_GPU_VK_CMD_BIND_BIND_GROUP &&
                 (c.flags & FEX_GPU_VK_BIND_GROUP_FLAG_DYNAMIC_OFFSET) != 0u) {
        saw_dyn_bind = true;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE && (c.flags & 1u) != 0u) {
        saw_blend_pipe = true;
      } else if (c.type == FEX_GPU_VK_CMD_CLEAR_ATTACHMENTS) {
        ++clear_att_count;
      }
    }
    CHECK(bind_group_creates == 2u);
    CHECK(saw_dyn_bind);
    CHECK(saw_blend_pipe);
    CHECK(clear_att_count == 1u);

    fex_vkFreeCommandBuffers(dev7, pool7, 1u, &cmd7);
    fex_vkDestroyCommandPool(dev7, pool7, nullptr);
    fex_vkDestroyPipeline(dev7, pipe7, nullptr);
    fex_vkDestroyRenderPass(dev7, rp7, nullptr);
    fex_vkDestroyPipelineLayout(dev7, pl7, nullptr);
    fex_vkDestroyShaderModule(dev7, vs7, nullptr);
    fex_vkDestroyShaderModule(dev7, fs7, nullptr);
    fex_vkDestroyDescriptorPool(dev7, dpool7, nullptr);
    fex_vkDestroyDescriptorSetLayout(dev7, dsl7, nullptr);
    fex_vkDestroyBuffer(dev7, ubo7, nullptr);
    fex_vkDestroyDevice(dev7, nullptr);
  }

  {
    // Wave 119b: dynamic rendering 1-color + depth routes through BEGIN_RENDER_PASS_MRT, plus timeline semaphore ops
    VkDevice dev8 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev8) == VK_SUCCESS && dev8 != nullptr);
    VkQueue q8 = nullptr;
    fex_vkGetDeviceQueue(dev8, 0u, 0u, &q8);

    VkImageCreateInfo ici_c{0, nullptr, 0, 1, 37, {64, 64, 1}, 1, 1, 1, 0, 0x10u, 0, 0, nullptr, 0};
    VkImageCreateInfo ici_d{0, nullptr, 0, 1, 126, {64, 64, 1}, 1, 1, 1, 0, 0x20u, 0, 0, nullptr, 0};
    VkImage c_img = nullptr, d_img = nullptr;
    CHECK(fex_vkCreateImage(dev8, &ici_c, nullptr, &c_img) == VK_SUCCESS);
    CHECK(fex_vkCreateImage(dev8, &ici_d, nullptr, &d_img) == VK_SUCCESS);

    VkImageViewCreateInfo ivci_c{0, nullptr, 0, c_img, 1, 37, {}, {0x1u, 0, 1, 0, 1}};
    VkImageViewCreateInfo ivci_d{0, nullptr, 0, d_img, 1, 126, {}, {0x2u, 0, 1, 0, 1}};
    VkImageView c_view = nullptr, d_view = nullptr;
    CHECK(fex_vkCreateImageView(dev8, &ivci_c, nullptr, &c_view) == VK_SUCCESS);
    CHECK(fex_vkCreateImageView(dev8, &ivci_d, nullptr, &d_view) == VK_SUCCESS);

    VkCommandPool pool8 = nullptr;
    VkCommandPoolCreateInfo cpci8{0, nullptr, 0, 0};
    CHECK(fex_vkCreateCommandPool(dev8, &cpci8, nullptr, &pool8) == VK_SUCCESS);
    VkCommandBuffer cmd8 = nullptr;
    VkCommandBufferAllocateInfo cbai8{0, nullptr, pool8, 0, 1};
    CHECK(fex_vkAllocateCommandBuffers(dev8, &cbai8, &cmd8) == VK_SUCCESS);

    mock.decoded.clear();
    VkCommandBufferBeginInfo cbbi8{0, nullptr, 0, nullptr};
    CHECK(fex_vkBeginCommandBuffer(cmd8, &cbbi8) == VK_SUCCESS);
    VkRenderingAttachmentInfo color_att8{};
    color_att8.imageView = c_view;
    color_att8.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    VkRenderingAttachmentInfo depth_att8{};
    depth_att8.imageView = d_view;
    depth_att8.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    VkRenderingInfo ri8{0, nullptr, 0, {{0, 0}, {64, 64}}, 1u, 0u, 1u, &color_att8, &depth_att8, nullptr};
    fex_vkCmdBeginRendering(cmd8, &ri8);
    fex_vkCmdEndRendering(cmd8);
    CHECK(fex_vkEndCommandBuffer(cmd8) == VK_SUCCESS);
    VkSubmitInfo sub8{0, nullptr, 0, nullptr, nullptr, 1, &cmd8, 0, nullptr};
    CHECK(fex_vkQueueSubmit(q8, 1u, &sub8, nullptr) == VK_SUCCESS);

    bool saw_mrt_depth = false;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_BEGIN_RENDERING && (c.flags & 2u) != 0u) {
        saw_mrt_depth = true;
      }
    }
    CHECK(saw_mrt_depth);

    VkSemaphoreTypeCreateInfo stci8{1000207002u, nullptr, 1u, 5ull};
    VkSemaphoreCreateInfo sci8{0, &stci8, 0};
    VkSemaphore sem8 = nullptr;
    CHECK(fex_vkCreateSemaphore(dev8, &sci8, nullptr, &sem8) == VK_SUCCESS);
    uint64_t val8 = 0ull;
    CHECK(fex_vkGetSemaphoreCounterValue(dev8, sem8, &val8) == VK_SUCCESS && val8 == 5ull);
    VkSemaphoreSignalInfo ssi8{0, nullptr, sem8, 3ull}; // lower value ignored
    CHECK(fex_vkSignalSemaphore(dev8, &ssi8) == VK_SUCCESS);
    CHECK(fex_vkGetSemaphoreCounterValue(dev8, sem8, &val8) == VK_SUCCESS && val8 == 5ull);
    ssi8.value = 9ull;
    CHECK(fex_vkSignalSemaphore(dev8, &ssi8) == VK_SUCCESS);
    CHECK(fex_vkGetSemaphoreCounterValue(dev8, sem8, &val8) == VK_SUCCESS && val8 == 9ull);
    const uint64_t wait_val8 = 9ull;
    VkSemaphoreWaitInfo swi8{0, nullptr, 1u /* WAIT_ANY */, 1u, &sem8, &wait_val8};
    CHECK(fex_vkWaitSemaphores(dev8, &swi8, 0ull) == VK_SUCCESS);

    fex_vkDestroySemaphore(dev8, sem8, nullptr);
    fex_vkFreeCommandBuffers(dev8, pool8, 1u, &cmd8);
    fex_vkDestroyCommandPool(dev8, pool8, nullptr);
    fex_vkDestroyImageView(dev8, c_view, nullptr);
    fex_vkDestroyImageView(dev8, d_view, nullptr);
    fex_vkDestroyImage(dev8, c_img, nullptr);
    fex_vkDestroyImage(dev8, d_img, nullptr);
    fex_vkDestroyDevice(dev8, nullptr);
  }

  // Wave 119b Sprint #14: DXVK 2.4.1 D3D_FEATURE_LEVEL_10_0 / 11_0 physical device caps
  {
    VkPhysicalDeviceProperties props{};
    fex_vkGetPhysicalDeviceProperties(phys, &props);
    auto read_u32 = [&](size_t off) {
      uint32_t v = 0;
      std::memcpy(&v, props.limits.raw + off, sizeof(v));
      return v;
    };
    CHECK(read_u32(20) >= 134217728u);  // maxTexelBufferElements (1 << 27)
    CHECK(read_u32(84) >= 64u);         // maxPerStageDescriptorStorageImages
    CHECK(read_u32(192) >= 1024u);      // maxGeometryOutputVertices
    CHECK(read_u32(216) >= 32768u);     // maxComputeSharedMemorySize
    CHECK(read_u32(232) >= 1024u);      // maxComputeWorkGroupInvocations
    CHECK(read_u32(376) == 0xFu);       // framebufferColorSampleCounts (1|2|4|8)
    CHECK(read_u32(396) == 0xFu);       // sampledImageColorSampleCounts (1|2|4|8)

    VkPhysicalDeviceFeatures feats{};
    fex_vkGetPhysicalDeviceFeatures(phys, &feats);
    CHECK(feats.features[43] == 1u);    // shaderResourceMinLod
    CHECK(feats.features[53] == 1u);    // variableMultisampleRate

    VkFormatProperties fp{};
    fex_vkGetPhysicalDeviceFormatProperties(phys, 44u, &fp);
    CHECK((fp.optimalTilingFeatures & 0xDD87u) == 0xDD87u);
    CHECK((fp.bufferFeatures & 0x7Fu) == 0x7Fu);

    uint32_t ext_count = 0;
    CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &ext_count, nullptr) == VK_SUCCESS);
    std::vector<VkExtensionProperties> exts(ext_count);
    CHECK(fex_vkEnumerateDeviceExtensionProperties(phys, nullptr, &ext_count, exts.data()) == VK_SUCCESS);
    bool has_tf = false;
    for (const auto& e : exts) {
      if (std::strcmp(e.extensionName, "VK_EXT_transform_feedback") == 0) has_tf = true;
    }
    CHECK(has_tf);

    VkPhysicalDeviceTransformFeedbackFeaturesEXT tf_feat{};
    tf_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT;
    VkPhysicalDeviceFeatures2 f2{};
    f2.pNext = &tf_feat;
    fex_vkGetPhysicalDeviceFeatures2(phys, &f2);
    CHECK(tf_feat.transformFeedback == 1u && tf_feat.geometryStreams == 1u);

    VkPhysicalDeviceVulkan12Properties p12{};
    p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
    VkPhysicalDeviceProperties2 props2{};
    props2.pNext = &p12;
    fex_vkGetPhysicalDeviceProperties2(phys, &props2);
    CHECK(p12.framebufferIntegerColorSampleCounts == 0xFu);

    VkPhysicalDeviceImageFormatInfo2 ifi{};
    VkImageFormatProperties2 ifp{};
    CHECK(fex_vkGetPhysicalDeviceImageFormatProperties2(phys, &ifi, &ifp) == VK_SUCCESS);
    CHECK(ifp.imageFormatProperties.sampleCounts == 0xFu);
    CHECK(ifp.imageFormatProperties.maxExtent.width >= 16384u);

    struct TestFormatProperties3 {
      uint32_t sType;
      void* pNext;
      uint64_t linearTilingFeatures;
      uint64_t optimalTilingFeatures;
      uint64_t bufferFeatures;
    };
    auto query_fp3 = [&](uint32_t fmt) {
      TestFormatProperties3 fp3{};
      fp3.sType = 1000360000u;
      VkFormatProperties2 fp2{};
      fp2.sType = 1000059002u;
      fp2.pNext = &fp3;
      fex_vkGetPhysicalDeviceFormatProperties2(phys, fmt, &fp2);
      return fp3;
    };
    const auto rgba8_fp3 = query_fp3(37u);  // VK_FORMAT_R8G8B8A8_UNORM
    CHECK((rgba8_fp3.optimalTilingFeatures & 0x80ull) == 0x80ull);
    CHECK((rgba8_fp3.optimalTilingFeatures & 0x100ull) == 0x100ull);
    CHECK((rgba8_fp3.optimalTilingFeatures & (1ull << 31)) != 0ull);
    CHECK((rgba8_fp3.optimalTilingFeatures & (1ull << 32)) != 0ull);
    CHECK((rgba8_fp3.bufferFeatures & 0x7Full) == 0x7Full);

    const auto bgra8_fp3 = query_fp3(44u);  // VK_FORMAT_B8G8R8A8_UNORM
    CHECK((bgra8_fp3.optimalTilingFeatures & 0x80ull) == 0x80ull);

    const auto d32_fp3 = query_fp3(126u);  // VK_FORMAT_D32_SFLOAT
    CHECK(d32_fp3.linearTilingFeatures == 0ull);
    CHECK(d32_fp3.bufferFeatures == 0ull);
    CHECK((d32_fp3.optimalTilingFeatures & 0x200ull) == 0x200ull);
    CHECK((d32_fp3.optimalTilingFeatures & (1ull << 33)) != 0ull);

    const auto bc1_fp3 = query_fp3(133u);  // VK_FORMAT_BC1_RGBA_UNORM_BLOCK
    CHECK((bc1_fp3.optimalTilingFeatures & 0x1ull) == 0x1ull);
    CHECK((bc1_fp3.optimalTilingFeatures & 0x80ull) == 0ull);
    CHECK((bc1_fp3.optimalTilingFeatures & (1ull << 31)) == 0ull);

    // Wave 122 Sprint #22: pNext zeroing for VkExternalImageFormatProperties & VkMemoryDedicatedRequirements
    struct TestExternalImageFormatProps {
      uint32_t sType;
      void* pNext;
      uint32_t externalMemoryFeatures;
      uint32_t exportFromImportedHandleTypes;
      uint32_t compatibleHandleTypes;
      uint32_t pad;
    } ext_ifp{1000071001u, nullptr, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u};
    VkImageFormatProperties2 ifp2_ext{};
    ifp2_ext.pNext = &ext_ifp;
    CHECK(fex_vkGetPhysicalDeviceImageFormatProperties2(phys, &ifi, &ifp2_ext) == VK_SUCCESS);
    CHECK(ext_ifp.externalMemoryFeatures == 0u);
    CHECK(ext_ifp.exportFromImportedHandleTypes == 0u);
    CHECK(ext_ifp.compatibleHandleTypes == 0u);
    CHECK(ifp2_ext.pNext == &ext_ifp);

    struct TestDedicatedReq {
      uint32_t sType;
      void* pNext;
      uint32_t prefersDedicatedAllocation;
      uint32_t requiresDedicatedAllocation;
    };
    TestDedicatedReq buf_ded{1000127000u, nullptr, 0xDEADBEEFu, 0xDEADBEEFu};
    VkBufferMemoryRequirementsInfo2 bmri{};
    bmri.buffer = buf;
    VkMemoryRequirements2 bmr2{};
    bmr2.pNext = &buf_ded;
    fex_vkGetBufferMemoryRequirements2(dev, &bmri, &bmr2);
    CHECK(buf_ded.prefersDedicatedAllocation == 0u);
    CHECK(buf_ded.requiresDedicatedAllocation == 0u);

    TestDedicatedReq img_ded{1000127000u, nullptr, 0xDEADBEEFu, 0xDEADBEEFu};
    VkImageMemoryRequirementsInfo2 imri{};
    imri.image = tex_img;
    VkMemoryRequirements2 imr2{};
    imr2.pNext = &img_ded;
    fex_vkGetImageMemoryRequirements2(dev, &imri, &imr2);
    CHECK(img_ded.prefersDedicatedAllocation == 0u);
    CHECK(img_ded.requiresDedicatedAllocation == 0u);
  }

  // Wave 260: gpu_written readback gating (CPU-only skips readback; GPU-written triggers readback)
  {
    VkDevice dev9 = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev9) == VK_SUCCESS && dev9 != nullptr);
    VkQueue queue9 = nullptr;
    fex_vkGetDeviceQueue(dev9, 0u, 0u, &queue9);
    CHECK(queue9 != nullptr);

    VkImageCreateInfo ici9{};
    ici9.imageType = 1u;  // VK_IMAGE_TYPE_2D
    ici9.format = 44u;    // VK_FORMAT_B8G8R8A8_UNORM
    ici9.extent = {4u, 4u, 1u};
    ici9.mipLevels = 1u;
    ici9.arrayLayers = 1u;
    ici9.samples = 1u;
    ici9.usage = 0x1u;    // TRANSFER_SRC
    VkImage tex_img9 = nullptr;
    CHECK(fex_vkCreateImage(dev9, &ici9, nullptr, &tex_img9) == VK_SUCCESS && tex_img9 != nullptr);

    g_readback_mock = ReadbackMockState{};
    VkBufferCreateInfo cpu_bci{};
    cpu_bci.size = 64u;
    cpu_bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VkBuffer cpu_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev9, &cpu_bci, nullptr, &cpu_buf) == VK_SUCCESS);

    VkMemoryAllocateInfo cpu_mai{};
    cpu_mai.allocationSize = 64u;
    VkDeviceMemory cpu_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev9, &cpu_mai, nullptr, &cpu_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev9, cpu_buf, cpu_mem, 0u) == VK_SUCCESS);
    void* cpu_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev9, cpu_mem, 0u, 64u, 0u, &cpu_ptr) == VK_SUCCESS);
    std::memset(cpu_ptr, 0x11, 64u);

    VkFenceCreateInfo fci{};
    fci.flags = 1u;  // signaled
    VkFence fence = nullptr;
    CHECK(fex_vkCreateFence(dev9, &fci, nullptr, &fence) == VK_SUCCESS);

    // (a) CPU-only mapped buffer skips readback on vkWaitForFences / vkQueueWaitIdle
    CHECK(fex_vkWaitForFences(dev9, 1u, &fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(fex_vkQueueWaitIdle(queue9) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 0u);

    // Explicit invalidate (0x80000000u) forces readback even when gpu_written is false
    void* inv_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev9, cpu_mem, 0u, 64u, 0x80000000u, &inv_ptr) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);
    CHECK(static_cast<const uint8_t*>(cpu_ptr)[0] == 0xAB);
    FexVkReadbackSyncRange inv_ranges9[4]{};
    CHECK(fex_vkDrainReadbackSyncRanges(dev9, inv_ranges9, 4u) == 1u);
    CHECK(inv_ranges9[0].memory == cpu_mem && inv_ranges9[0].offset == 0u && inv_ranges9[0].size == 64u);

    // (b) GPU-written mapped buffer (vkCmdCopyImageToBuffer) triggers readback on vkWaitForFences & vkQueueWaitIdle
    g_readback_mock = ReadbackMockState{};
    g_readback_mock.fill_byte = 0xCD;
    VkBufferCreateInfo gpu_bci{};
    gpu_bci.size = 64u;
    gpu_bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer gpu_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev9, &gpu_bci, nullptr, &gpu_buf) == VK_SUCCESS);
    VkDeviceMemory gpu_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev9, &cpu_mai, nullptr, &gpu_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev9, gpu_buf, gpu_mem, 0u) == VK_SUCCESS);
    void* gpu_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev9, gpu_mem, 0u, 64u, 0u, &gpu_ptr) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 0u);  // not yet gpu_written

    VkCommandPool pool2 = nullptr;
    VkCommandPoolCreateInfo cpci2{};
    CHECK(fex_vkCreateCommandPool(dev9, &cpci2, nullptr, &pool2) == VK_SUCCESS);
    VkCommandBuffer cmd2 = nullptr;
    VkCommandBufferAllocateInfo cbai2{};
    cbai2.commandPool = pool2;
    cbai2.commandBufferCount = 1u;
    CHECK(fex_vkAllocateCommandBuffers(dev9, &cbai2, &cmd2) == VK_SUCCESS);
    VkCommandBufferBeginInfo cbbi2{};
    CHECK(fex_vkBeginCommandBuffer(cmd2, &cbbi2) == VK_SUCCESS);
    VkBufferImageCopy bic{};
    bic.imageExtent = {4u, 4u, 1u};
    fex_vkCmdCopyImageToBuffer(cmd2, tex_img9, 6u, gpu_buf, 1u, &bic);
    CHECK(fex_vkEndCommandBuffer(cmd2) == VK_SUCCESS);

    // Record alone must not trigger readback before vkQueueSubmit.
    CHECK(fex_vkWaitForFences(dev9, 1u, &fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 0u);

    VkSubmitInfo si2{};
    si2.commandBufferCount = 1u;
    si2.pCommandBuffers = &cmd2;
    g_readback_mock.return_byte_count = true;
    CHECK(fex_vkQueueSubmit(queue9, 1u, &si2, fence) == VK_SUCCESS);

    CHECK(fex_vkWaitForFences(dev9, 1u, &fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);
    CHECK(g_readback_mock.last_size == 64u);
    CHECK(static_cast<const uint8_t*>(gpu_ptr)[0] == 0xCD);
    CHECK(static_cast<const uint8_t*>(gpu_ptr)[63] == 0xCD);
    FexVkReadbackSyncRange rb_ranges9[4]{};
    CHECK(fex_vkDrainReadbackSyncRanges(dev9, rb_ranges9, 4u) == 1u);
    CHECK(rb_ranges9[0].memory == gpu_mem && rb_ranges9[0].offset == 0u && rb_ranges9[0].size == 64u);

    // Already-synced gpu_buf does not re-readback redundantly on subsequent waits/polls.
    CHECK(fex_vkQueueWaitIdle(queue9) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);

    CHECK(fex_vkGetFenceStatus(dev9, fence) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);

    const size_t decoded_before_linear_image = mock.decoded.size();
    VkImage linear_img = nullptr;
    CHECK(fex_vkCreateImage(dev9, &ici9, nullptr, &linear_img) == VK_SUCCESS && linear_img != nullptr);
    VkDeviceMemory img_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev9, &cpu_mai, nullptr, &img_mem) == VK_SUCCESS);
    CHECK(fex_vkBindImageMemory(dev9, linear_img, img_mem, 0u) == VK_SUCCESS);
    void* img_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev9, img_mem, 0u, 64u, 0u, &img_ptr) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);  // not yet gpu_written

    VkCommandBuffer cmd3 = nullptr;
    CHECK(fex_vkAllocateCommandBuffers(dev9, &cbai2, &cmd3) == VK_SUCCESS);
    CHECK(fex_vkBeginCommandBuffer(cmd3, &cbbi2) == VK_SUCCESS);
    VkImageCopy ic{};
    ic.extent = {4u, 4u, 1u};
    fex_vkCmdCopyImage(cmd3, tex_img9, 6u, linear_img, 7u, 1u, &ic);
    CHECK(fex_vkEndCommandBuffer(cmd3) == VK_SUCCESS);

    VkSubmitInfo si3{};
    si3.commandBufferCount = 1u;
    si3.pCommandBuffers = &cmd3;
    CHECK(fex_vkQueueSubmit(queue9, 1u, &si3, fence) == VK_SUCCESS);

    g_readback_mock.fill_byte = 0xEF;
    CHECK(fex_vkGetFenceStatus(dev9, fence) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 2u);  // linear_img only
    CHECK(static_cast<const uint8_t*>(img_ptr)[0] == 0xEF);
    CHECK(static_cast<const uint8_t*>(img_ptr)[63] == 0xEF);

    const uint32_t image_readback_buffer_id = g_readback_mock.last_buffer_id;
    CHECK(image_readback_buffer_id != 0u);
    uint32_t linear_image_id = 0u;
    uint32_t image_readback_device_id = 0u;
    for (size_t i = decoded_before_linear_image; i < mock.decoded.size(); ++i) {
      const auto& c = mock.decoded[i];
      if (c.type == FEX_GPU_VK_CMD_COPY_IMAGE) {
        FexGpuVkCmdCopyImage pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        linear_image_id = pkt.dst_image_id;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_BUFFER && c.w0 == image_readback_buffer_id) {
        FexGpuVkCmdCreateBuffer pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        image_readback_device_id = pkt.device_id;
      }
    }
    CHECK(linear_image_id != 0u && image_readback_device_id != 0u);

    fex_vkUnmapMemory(dev9, img_mem);
    mock.decoded.clear();
    fex_vkDestroyImage(dev9, linear_img, nullptr);
    CHECK(fex_vkQueueSubmit(queue9, 0u, nullptr, nullptr) == VK_SUCCESS);
    size_t destroy_scratch_index = SIZE_MAX;
    size_t destroy_image_index = SIZE_MAX;
    for (size_t i = 0; i < mock.decoded.size(); ++i) {
      const auto& c = mock.decoded[i];
      if (c.type == FEX_GPU_VK_CMD_DESTROY_BUFFER) {
        FexGpuVkCmdDestroyBuffer pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (pkt.buffer_id == image_readback_buffer_id) {
          CHECK(pkt.device_id == image_readback_device_id);
          destroy_scratch_index = i;
        }
      } else if (c.type == FEX_GPU_VK_CMD_DESTROY_IMAGE) {
        FexGpuVkCmdDestroyImage pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (pkt.image_id == linear_image_id) {
          CHECK(pkt.device_id == image_readback_device_id);
          destroy_image_index = i;
        }
      }
    }
    CHECK(destroy_scratch_index < destroy_image_index);
    mock.decoded.clear();
    mock.fail_next_submit_ebadf = 1;
    CHECK(fex_vkQueueSubmit(queue9, 0u, nullptr, nullptr) == VK_SUCCESS);
    bool replayed_image_readback_buffer = false;
    bool replayed_linear_image = false;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_CREATE_BUFFER && c.w0 == image_readback_buffer_id) {
        replayed_image_readback_buffer = true;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE) {
        FexGpuVkCmdCreateImage pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (pkt.image_id == linear_image_id) replayed_linear_image = true;
      }
    }
    CHECK(!replayed_image_readback_buffer && !replayed_linear_image);
    fex_vkFreeMemory(dev9, img_mem, nullptr);

    fex_vkDestroyCommandPool(dev9, pool2, nullptr);
    fex_vkDestroyFence(dev9, fence, nullptr);
    fex_vkUnmapMemory(dev9, gpu_mem);
    fex_vkDestroyBuffer(dev9, gpu_buf, nullptr);
    fex_vkFreeMemory(dev9, gpu_mem, nullptr);
    fex_vkUnmapMemory(dev9, cpu_mem);
    fex_vkDestroyBuffer(dev9, cpu_buf, nullptr);
    fex_vkFreeMemory(dev9, cpu_mem, nullptr);
    fex_vkDestroyImage(dev9, tex_img9, nullptr);
    fex_vkDestroyDevice(dev9, nullptr);
  }

  // Wave 272: large VkDeviceMemory allocations use demand-paged zero-initialized mmap.
  {
    VkDevice dev10 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev10) == VK_SUCCESS && dev10 != nullptr);
    VkMemoryAllocateInfo big_mai{};
    big_mai.allocationSize = 64ull * 1024ull * 1024ull;
    big_mai.memoryTypeIndex = 1u;
    VkDeviceMemory big_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev10, &big_mai, nullptr, &big_mem) == VK_SUCCESS && big_mem != nullptr);
    void* big_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev10, big_mem, 0u, 4096u, 0u, &big_ptr) == VK_SUCCESS && big_ptr != nullptr);
    CHECK(static_cast<const uint8_t*>(big_ptr)[0] == 0u);
    static_cast<uint8_t*>(big_ptr)[0] = 0x5Au;
    CHECK(static_cast<const uint8_t*>(big_ptr)[0] == 0x5Au);
    fex_vkUnmapMemory(dev10, big_mem);
    fex_vkFreeMemory(dev10, big_mem, nullptr);
    fex_vkDestroyDevice(dev10, nullptr);
  }

  // Wave 280: D3D9/DXVK graphics pipeline, render pass, negative-Y viewport, and scissor recording.
  {
    VkDevice dev11 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev11) == VK_SUCCESS && dev11 != nullptr);
    VkQueue q11 = nullptr;
    fex_vkGetDeviceQueue(dev11, 0u, 0u, &q11);
    CHECK(q11 != nullptr);

    VkAttachmentDescription att{};
    att.format = VK_FORMAT_B8G8R8A8_UNORM;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = 0u; /* VK_ATTACHMENT_STORE_OP_STORE */
    VkRenderPassCreateInfo rp_ci{};
    rp_ci.attachmentCount = 1u;
    rp_ci.pAttachments = &att;
    VkRenderPass rp11 = nullptr;
    CHECK(fex_vkCreateRenderPass(dev11, &rp_ci, nullptr, &rp11) == VK_SUCCESS && rp11 != nullptr);

    const uint32_t dummy_spirv[4] = {0x07230203u, 0x00010000u, 0u, 1u};
    VkShaderModuleCreateInfo sm_ci{};
    sm_ci.codeSize = sizeof(dummy_spirv);
    sm_ci.pCode = dummy_spirv;
    VkShaderModule vs11 = nullptr;
    VkShaderModule fs11 = nullptr;
    CHECK(fex_vkCreateShaderModule(dev11, &sm_ci, nullptr, &vs11) == VK_SUCCESS);
    CHECK(fex_vkCreateShaderModule(dev11, &sm_ci, nullptr, &fs11) == VK_SUCCESS);

    VkPipelineLayoutCreateInfo pl_ci{};
    VkPipelineLayout pl11 = nullptr;
    CHECK(fex_vkCreatePipelineLayout(dev11, &pl_ci, nullptr, &pl11) == VK_SUCCESS);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs11;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs11;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vb_desc{0u, 28u, 0u};
    VkVertexInputAttributeDescription va_desc[2]{
        {0u, 0u, VK_FORMAT_R32G32B32_SFLOAT, 0u},
        {1u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 12u},
    };
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.vertexBindingDescriptionCount = 1u;
    vi.pVertexBindingDescriptions = &vb_desc;
    vi.vertexAttributeDescriptionCount = 2u;
    vi.pVertexAttributeDescriptions = va_desc;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.topology = 3u; /* VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST */
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.cullMode = VK_CULL_MODE_BACK_BIT;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;

    VkGraphicsPipelineCreateInfo gp_ci{};
    gp_ci.stageCount = 2u;
    gp_ci.pStages = stages;
    gp_ci.pVertexInputState = &vi;
    gp_ci.pInputAssemblyState = &ia;
    gp_ci.pRasterizationState = &rs;
    gp_ci.layout = pl11;
    gp_ci.renderPass = rp11;
    VkPipeline pipe11 = nullptr;
    CHECK(fex_vkCreateGraphicsPipelines(dev11, nullptr, 1u, &gp_ci, nullptr, &pipe11) == VK_SUCCESS && pipe11 != nullptr);

    VkCommandPoolCreateInfo cp_ci{};
    VkCommandPool cp11 = nullptr;
    CHECK(fex_vkCreateCommandPool(dev11, &cp_ci, nullptr, &cp11) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cb_ai{};
    cb_ai.commandPool = cp11;
    cb_ai.commandBufferCount = 1u;
    VkCommandBuffer cb11 = nullptr;
    CHECK(fex_vkAllocateCommandBuffers(dev11, &cb_ai, &cb11) == VK_SUCCESS);

    VkCommandBufferBeginInfo bi{};
    CHECK(fex_vkBeginCommandBuffer(cb11, &bi) == VK_SUCCESS);
    fex_vkCmdBindPipeline(cb11, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe11);
    VkViewport vp{0.0f, 480.0f, 640.0f, -480.0f, 0.0f, 1.0f};
    fex_vkCmdSetViewport(cb11, 0u, 1u, &vp);
    VkRect2D sc{{0, 0}, {640u, 480u}};
    fex_vkCmdSetScissor(cb11, 0u, 1u, &sc);
    fex_vkCmdDraw(cb11, 3u, 1u, 0u, 0u);
    CHECK(fex_vkEndCommandBuffer(cb11) == VK_SUCCESS);

    fex_vkFreeCommandBuffers(dev11, cp11, 1u, &cb11);
    fex_vkDestroyCommandPool(dev11, cp11, nullptr);
    fex_vkDestroyPipeline(dev11, pipe11, nullptr);
    fex_vkDestroyPipelineLayout(dev11, pl11, nullptr);
    fex_vkDestroyShaderModule(dev11, fs11, nullptr);
    fex_vkDestroyShaderModule(dev11, vs11, nullptr);
    fex_vkDestroyRenderPass(dev11, rp11, nullptr);
    fex_vkDestroyDevice(dev11, nullptr);
  }

  // Wave 281: 16-bit + 32-bit index buffer bind, vkCmdDrawIndexed, and vkQueueSubmit null-guards.
  {
    VkDevice dev12 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev12) == VK_SUCCESS && dev12 != nullptr);
    VkQueue q12 = nullptr;
    fex_vkGetDeviceQueue(dev12, 0u, 0u, &q12);
    CHECK(q12 != nullptr);

    VkBufferCreateInfo ib_ci{};
    ib_ci.size = 64u;
    ib_ci.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    VkBuffer ib = nullptr;
    CHECK(fex_vkCreateBuffer(dev12, &ib_ci, nullptr, &ib) == VK_SUCCESS && ib != nullptr);

    VkMemoryRequirements ib_mr{};
    fex_vkGetBufferMemoryRequirements(dev12, ib, &ib_mr);
    VkMemoryAllocateInfo ib_ai{};
    ib_ai.allocationSize = ib_mr.size;
    ib_ai.memoryTypeIndex = 1u;
    VkDeviceMemory ib_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev12, &ib_ai, nullptr, &ib_mem) == VK_SUCCESS && ib_mem != nullptr);
    CHECK(fex_vkBindBufferMemory(dev12, ib, ib_mem, 0u) == VK_SUCCESS);

    void* ib_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev12, ib_mem, 0u, 64u, 0u, &ib_ptr) == VK_SUCCESS && ib_ptr != nullptr);
    auto* u16 = static_cast<uint16_t*>(ib_ptr);
    u16[0] = 0u;
    u16[1] = 1u;
    u16[2] = 2u;
    auto* u32 = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ib_ptr) + 16u);
    u32[0] = 0u;
    u32[1] = 1u;
    u32[2] = 2u;
    fex_vkUnmapMemory(dev12, ib_mem);

    VkCommandPoolCreateInfo cp_ci{};
    VkCommandPool cp12 = nullptr;
    CHECK(fex_vkCreateCommandPool(dev12, &cp_ci, nullptr, &cp12) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cb_ai{};
    cb_ai.commandPool = cp12;
    cb_ai.commandBufferCount = 1u;
    VkCommandBuffer cb12 = nullptr;
    CHECK(fex_vkAllocateCommandBuffers(dev12, &cb_ai, &cb12) == VK_SUCCESS);

    VkCommandBufferBeginInfo bi{};
    CHECK(fex_vkBeginCommandBuffer(cb12, &bi) == VK_SUCCESS);
    fex_vkCmdBindIndexBuffer(cb12, ib, 0u, 0u /* VK_INDEX_TYPE_UINT16 */);
    fex_vkCmdDrawIndexed(cb12, 3u, 1u, 0u, 0, 0u);
    fex_vkCmdBindIndexBuffer(cb12, ib, 16u, 1u /* VK_INDEX_TYPE_UINT32 */);
    fex_vkCmdDrawIndexed(cb12, 3u, 2u, 0u, -1, 0u);
    CHECK(fex_vkEndCommandBuffer(cb12) == VK_SUCCESS);

    CHECK(fex_vkQueueSubmit(q12, 1u, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkSubmitInfo null_cb_si{};
    null_cb_si.commandBufferCount = 1u;
    null_cb_si.pCommandBuffers = nullptr;
    CHECK(fex_vkQueueSubmit(q12, 1u, &null_cb_si, nullptr) == VK_SUCCESS);

    VkSubmitInfo si{};
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cb12;
    CHECK(fex_vkQueueSubmit(q12, 1u, &si, nullptr) == VK_SUCCESS);

    fex_vkFreeCommandBuffers(dev12, cp12, 1u, &cb12);
    fex_vkDestroyCommandPool(dev12, cp12, nullptr);
    fex_vkDestroyBuffer(dev12, ib, nullptr);
    fex_vkFreeMemory(dev12, ib_mem, nullptr);
    fex_vkDestroyDevice(dev12, nullptr);
  }

  // Wave 282: sampler, blend constants, depth bias, and vkCmdDraw null/recording guards.
  {
    VkDevice dev13 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev13) == VK_SUCCESS && dev13 != nullptr);
    VkQueue q13 = nullptr;
    fex_vkGetDeviceQueue(dev13, 0u, 0u, &q13);
    CHECK(q13 != nullptr);

    VkSamplerCreateInfo sci{};
    sci.magFilter = 1u; /* VK_FILTER_LINEAR */
    sci.minFilter = 1u; /* VK_FILTER_LINEAR */
    sci.addressModeU = 2u; /* VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE */
    sci.addressModeV = 2u; /* VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE */
    VkSampler smp13 = nullptr;
    CHECK(fex_vkCreateSampler(nullptr, &sci, nullptr, &smp13) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateSampler(dev13, nullptr, nullptr, &smp13) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateSampler(dev13, &sci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateSampler(dev13, &sci, nullptr, &smp13) == VK_SUCCESS && smp13 != nullptr);

    VkSamplerCreateInfo sci_unnorm = sci;
    sci_unnorm.unnormalizedCoordinates = 1u;
    VkSampler smp13_unnorm = nullptr;
    CHECK(fex_vkCreateSampler(dev13, &sci_unnorm, nullptr, &smp13_unnorm) == VK_SUCCESS && smp13_unnorm != nullptr);

    VkCommandPoolCreateInfo cp_ci{};
    VkCommandPool cp13 = nullptr;
    CHECK(fex_vkCreateCommandPool(dev13, &cp_ci, nullptr, &cp13) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cb_ai{};
    cb_ai.commandPool = cp13;
    cb_ai.commandBufferCount = 1u;
    VkCommandBuffer cb13 = nullptr;
    CHECK(fex_vkAllocateCommandBuffers(dev13, &cb_ai, &cb13) == VK_SUCCESS);

    const float blend[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    // Calls before vkBeginCommandBuffer or with null pointers must be safe no-ops.
    fex_vkCmdSetBlendConstants(nullptr, blend);
    fex_vkCmdSetBlendConstants(cb13, blend);
    fex_vkCmdSetDepthBias(nullptr, -1.5f, 0.0f, 2.0f);
    fex_vkCmdSetDepthBias(cb13, -1.5f, 0.0f, 2.0f);
    fex_vkCmdDraw(nullptr, 3u, 1u, 0u, 0u);
    fex_vkCmdDraw(cb13, 3u, 1u, 0u, 0u);

    VkCommandBufferBeginInfo bi{};
    CHECK(fex_vkBeginCommandBuffer(cb13, &bi) == VK_SUCCESS);
    fex_vkCmdSetBlendConstants(cb13, nullptr);
    fex_vkCmdSetBlendConstants(cb13, blend);
    fex_vkCmdSetDepthBias(cb13, -1.5f, 0.0f, 2.0f);
    fex_vkCmdDraw(cb13, 3u, 1u, 0u, 0u);
    CHECK(fex_vkEndCommandBuffer(cb13) == VK_SUCCESS);

    VkSubmitInfo si{};
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cb13;
    CHECK(fex_vkQueueSubmit(q13, 1u, &si, nullptr) == VK_SUCCESS);

    fex_vkFreeCommandBuffers(dev13, cp13, 1u, &cb13);
    fex_vkDestroyCommandPool(dev13, cp13, nullptr);
    fex_vkDestroySampler(dev13, smp13_unnorm, nullptr);
    fex_vkDestroySampler(dev13, smp13, nullptr);
    fex_vkDestroyDevice(dev13, nullptr);
  }

  // Wave 283: vkCreateImageView, vkCreateDescriptorSetLayout, and vkUpdateDescriptorSets null/bounds guards.
  {
    VkDevice dev14 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev14) == VK_SUCCESS && dev14 != nullptr);

    VkImageCreateInfo ici{};
    ici.imageType = 1u;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {16u, 16u, 1u};
    ici.mipLevels = 2u;
    ici.arrayLayers = 2u;
    ici.samples = 1u;
    VkImage img14 = nullptr;
    CHECK(fex_vkCreateImage(dev14, &ici, nullptr, &img14) == VK_SUCCESS && img14 != nullptr);

    VkImageViewCreateInfo ivci{};
    ivci.image = img14;
    ivci.viewType = 1u;
    ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
    ivci.subresourceRange.aspectMask = 1u;
    ivci.subresourceRange.levelCount = 0xFFFFFFFFu;
    ivci.subresourceRange.layerCount = 0xFFFFFFFFu;
    VkImageView iv14 = nullptr;
    CHECK(fex_vkCreateImageView(nullptr, &ivci, nullptr, &iv14) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateImageView(dev14, nullptr, nullptr, &iv14) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateImageView(dev14, &ivci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateImageView(dev14, &ivci, nullptr, &iv14) == VK_SUCCESS && iv14 != nullptr);

    VkDescriptorSetLayoutCreateInfo dslci{};
    VkDescriptorSetLayout dsl14 = nullptr;
    CHECK(fex_vkCreateDescriptorSetLayout(nullptr, &dslci, nullptr, &dsl14) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateDescriptorSetLayout(dev14, nullptr, nullptr, &dsl14) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateDescriptorSetLayout(dev14, &dslci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateDescriptorSetLayout(dev14, &dslci, nullptr, &dsl14) == VK_SUCCESS && dsl14 != nullptr);

    VkDescriptorPoolCreateInfo dpci{};
    VkDescriptorPool dp14 = nullptr;
    CHECK(fex_vkCreateDescriptorPool(dev14, &dpci, nullptr, &dp14) == VK_SUCCESS && dp14 != nullptr);
    VkDescriptorSetAllocateInfo dsai{};
    dsai.descriptorPool = dp14;
    dsai.descriptorSetCount = 1u;
    dsai.pSetLayouts = &dsl14;
    VkDescriptorSet dset14 = nullptr;
    CHECK(fex_vkAllocateDescriptorSets(dev14, &dsai, &dset14) == VK_SUCCESS && dset14 != nullptr);

    // Null / zero-count guards must all be safe no-ops.
    fex_vkUpdateDescriptorSets(nullptr, 1u, nullptr, 0u, nullptr);
    fex_vkUpdateDescriptorSets(dev14, 1u, nullptr, 0u, nullptr);
    VkWriteDescriptorSet empty_w{};
    empty_w.dstSet = dset14;
    empty_w.descriptorCount = 0u;
    empty_w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    empty_w.pBufferInfo = nullptr;
    fex_vkUpdateDescriptorSets(dev14, 1u, &empty_w, 0u, nullptr);

    VkDescriptorImageInfo img_info{};
    img_info.imageView = iv14;
    VkWriteDescriptorSet img_w{};
    img_w.dstSet = dset14;
    img_w.dstBinding = 0u;
    img_w.descriptorCount = 1u;
    img_w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    img_w.pImageInfo = &img_info;
    fex_vkUpdateDescriptorSets(dev14, 1u, &img_w, 0u, nullptr);

    fex_vkDestroyDescriptorPool(dev14, dp14, nullptr);
    fex_vkDestroyDescriptorSetLayout(dev14, dsl14, nullptr);
    fex_vkDestroyImageView(dev14, iv14, nullptr);
    fex_vkDestroyImage(dev14, img14, nullptr);
    fex_vkDestroyDevice(dev14, nullptr);
  }

  // Wave 285: vkCreateBuffer, vkBindBufferMemory, vkCreateImage, vkBindImageMemory null/offset guards.
  {
    VkDevice dev15 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev15) == VK_SUCCESS && dev15 != nullptr);

    VkBufferCreateInfo bci{};
    bci.size = 512u;
    bci.usage = 1u;
    VkBuffer buf15 = nullptr;
    CHECK(fex_vkCreateBuffer(nullptr, &bci, nullptr, &buf15) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateBuffer(dev15, nullptr, nullptr, &buf15) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateBuffer(dev15, &bci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateBuffer(dev15, &bci, nullptr, &buf15) == VK_SUCCESS && buf15 != nullptr);

    VkMemoryAllocateInfo mai{};
    mai.allocationSize = 4096u;
    mai.memoryTypeIndex = 1u;
    VkDeviceMemory mem15 = nullptr;
    CHECK(fex_vkAllocateMemory(dev15, &mai, nullptr, &mem15) == VK_SUCCESS && mem15 != nullptr);

    CHECK(fex_vkBindBufferMemory(dev15, nullptr, mem15, 0u) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindBufferMemory(dev15, buf15, nullptr, 0u) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindBufferMemory(dev15, buf15, mem15, 8192u) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindBufferMemory(dev15, buf15, mem15, 256u) == VK_SUCCESS);

    VkImageCreateInfo ici{};
    ici.imageType = 1u;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {0u, 0u, 0u};
    ici.mipLevels = 0u;
    ici.arrayLayers = 0u;
    ici.samples = 0u;
    VkImage img15 = nullptr;
    CHECK(fex_vkCreateImage(nullptr, &ici, nullptr, &img15) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateImage(dev15, nullptr, nullptr, &img15) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateImage(dev15, &ici, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateImage(dev15, &ici, nullptr, &img15) == VK_SUCCESS && img15 != nullptr);

    CHECK(fex_vkBindImageMemory(dev15, nullptr, mem15, 0u) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindImageMemory(dev15, img15, nullptr, 0u) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindImageMemory(dev15, img15, mem15, 8192u) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindImageMemory(dev15, img15, mem15, 512u) == VK_SUCCESS);

    fex_vkDestroyImage(dev15, img15, nullptr);
    fex_vkDestroyBuffer(dev15, buf15, nullptr);
    fex_vkFreeMemory(dev15, mem15, nullptr);
    fex_vkDestroyDevice(dev15, nullptr);
  }

  // Wave 286: vkCreateShaderModule, vkCreatePipelineLayout, vkCreateRenderPass, vkCreateFramebuffer guards.
  {
    VkDevice dev16 = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev16) == VK_SUCCESS && dev16 != nullptr);

    const uint32_t spirv[4] = {0x07230203u, 0x00010000u, 0u, 1u};
    VkShaderModuleCreateInfo smci{};
    smci.codeSize = sizeof(spirv);
    smci.pCode = spirv;
    VkShaderModule sm16 = nullptr;
    CHECK(fex_vkCreateShaderModule(nullptr, &smci, nullptr, &sm16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateShaderModule(dev16, nullptr, nullptr, &sm16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateShaderModule(dev16, &smci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    VkShaderModuleCreateInfo smci_bad = smci;
    smci_bad.codeSize = 0u;
    CHECK(fex_vkCreateShaderModule(dev16, &smci_bad, nullptr, &sm16) == VK_ERROR_INITIALIZATION_FAILED);
    smci_bad.codeSize = 6u; // unaligned
    CHECK(fex_vkCreateShaderModule(dev16, &smci_bad, nullptr, &sm16) == VK_ERROR_INITIALIZATION_FAILED);
    smci_bad.codeSize = sizeof(spirv);
    smci_bad.pCode = nullptr;
    CHECK(fex_vkCreateShaderModule(dev16, &smci_bad, nullptr, &sm16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateShaderModule(dev16, &smci, nullptr, &sm16) == VK_SUCCESS && sm16 != nullptr);

    VkDescriptorSetLayoutCreateInfo dsl_ci{};
    VkDescriptorSetLayout dsl16 = nullptr;
    CHECK(fex_vkCreateDescriptorSetLayout(dev16, &dsl_ci, nullptr, &dsl16) == VK_SUCCESS);
    VkDescriptorSetLayout set_layouts[6] = {dsl16, dsl16, dsl16, dsl16, dsl16, dsl16};
    VkPipelineLayoutCreateInfo pl_ci{};
    pl_ci.setLayoutCount = 6u;
    pl_ci.pSetLayouts = set_layouts;
    VkPipelineLayout pl16 = nullptr;
    CHECK(fex_vkCreatePipelineLayout(nullptr, &pl_ci, nullptr, &pl16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreatePipelineLayout(dev16, nullptr, nullptr, &pl16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreatePipelineLayout(dev16, &pl_ci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreatePipelineLayout(dev16, &pl_ci, nullptr, &pl16) == VK_SUCCESS && pl16 != nullptr);

    VkRenderPass rp16 = nullptr;
    CHECK(fex_vkCreateRenderPass(nullptr, nullptr, nullptr, &rp16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateRenderPass(dev16, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateRenderPass(dev16, nullptr, nullptr, &rp16) == VK_SUCCESS && rp16 != nullptr);

    VkImageCreateInfo ici{};
    ici.imageType = 1u;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {8u, 8u, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = 1u;
    VkImage img16 = nullptr;
    CHECK(fex_vkCreateImage(dev16, &ici, nullptr, &img16) == VK_SUCCESS);
    VkImageViewCreateInfo ivci{};
    ivci.image = img16;
    ivci.viewType = 1u;
    ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
    ivci.subresourceRange.aspectMask = 1u;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = 1u;
    VkImageView iv16 = nullptr;
    CHECK(fex_vkCreateImageView(dev16, &ivci, nullptr, &iv16) == VK_SUCCESS);

    VkImageView atts[6] = {iv16, iv16, iv16, iv16, iv16, iv16};
    VkFramebufferCreateInfo fb_ci{};
    fb_ci.renderPass = rp16;
    fb_ci.attachmentCount = 6u;
    fb_ci.pAttachments = atts;
    VkFramebuffer fb16 = nullptr;
    CHECK(fex_vkCreateFramebuffer(nullptr, &fb_ci, nullptr, &fb16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateFramebuffer(dev16, &fb_ci, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateFramebuffer(dev16, &fb_ci, nullptr, &fb16) == VK_SUCCESS && fb16 != nullptr);

    // Null-pointer, zero-count, and vertex-layout overflow guards for
    // DescriptorPool / AllocateDescriptorSets / GraphicsPipelines / CommandPool.
    VkDescriptorPoolSize dps16{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u};
    VkDescriptorPoolCreateInfo dpci16{0, nullptr, 0, 1u, 1u, &dps16};
    VkDescriptorPool dpool16 = reinterpret_cast<VkDescriptorPool>(0x1);
    CHECK(fex_vkCreateDescriptorPool(nullptr, &dpci16, nullptr, &dpool16) == VK_ERROR_INITIALIZATION_FAILED &&
          dpool16 == nullptr);
    dpool16 = reinterpret_cast<VkDescriptorPool>(0x1);
    CHECK(fex_vkCreateDescriptorPool(dev16, nullptr, nullptr, &dpool16) == VK_ERROR_INITIALIZATION_FAILED &&
          dpool16 == nullptr);
    CHECK(fex_vkCreateDescriptorPool(dev16, &dpci16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkDescriptorPoolCreateInfo dpci16_bad = dpci16;
    dpci16_bad.pPoolSizes = nullptr;
    dpool16 = reinterpret_cast<VkDescriptorPool>(0x1);
    CHECK(fex_vkCreateDescriptorPool(dev16, &dpci16_bad, nullptr, &dpool16) == VK_ERROR_INITIALIZATION_FAILED &&
          dpool16 == nullptr);

    VkDescriptorSetAllocateInfo dsai16{0, nullptr, nullptr, 1u, &dsl16};
    VkDescriptorSet dset16 = nullptr;
    CHECK(fex_vkAllocateDescriptorSets(nullptr, &dsai16, &dset16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkAllocateDescriptorSets(dev16, nullptr, &dset16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkAllocateDescriptorSets(dev16, &dsai16, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkDescriptorSetAllocateInfo dsai16_zero{0, nullptr, nullptr, 0u, nullptr};
    CHECK(fex_vkAllocateDescriptorSets(dev16, &dsai16_zero, nullptr) == VK_SUCCESS);

    VkGraphicsPipelineCreateInfo gpci16{};
    VkPipeline gp16 = reinterpret_cast<VkPipeline>(0x1);
    CHECK(fex_vkCreateGraphicsPipelines(nullptr, nullptr, 1u, &gpci16, nullptr, &gp16) == VK_ERROR_INITIALIZATION_FAILED &&
          gp16 == nullptr);
    gp16 = reinterpret_cast<VkPipeline>(0x1);
    CHECK(fex_vkCreateGraphicsPipelines(dev16, nullptr, 1u, nullptr, nullptr, &gp16) == VK_ERROR_INITIALIZATION_FAILED &&
          gp16 == nullptr);
    CHECK(fex_vkCreateGraphicsPipelines(dev16, nullptr, 1u, &gpci16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateGraphicsPipelines(dev16, nullptr, 0u, nullptr, nullptr, nullptr) == VK_SUCCESS);

    VkVertexInputBindingDescription vb16{};
    VkPipelineVertexInputStateCreateInfo vi16_overflow{};
    vi16_overflow.vertexBindingDescriptionCount = 0x10000001u;
    vi16_overflow.pVertexBindingDescriptions = &vb16;
    VkGraphicsPipelineCreateInfo gpci16_overflow{};
    gpci16_overflow.pVertexInputState = &vi16_overflow;
    gp16 = reinterpret_cast<VkPipeline>(0x1);
    CHECK(fex_vkCreateGraphicsPipelines(dev16, nullptr, 1u, &gpci16_overflow, nullptr, &gp16) ==
              VK_ERROR_INITIALIZATION_FAILED &&
          gp16 == nullptr);

    VkCommandPoolCreateInfo cpci16{};
    VkCommandPool cp16 = reinterpret_cast<VkCommandPool>(0x1);
    CHECK(fex_vkCreateCommandPool(nullptr, &cpci16, nullptr, &cp16) == VK_ERROR_INITIALIZATION_FAILED &&
          cp16 == nullptr);
    cp16 = reinterpret_cast<VkCommandPool>(0x1);
    CHECK(fex_vkCreateCommandPool(dev16, nullptr, nullptr, &cp16) == VK_ERROR_INITIALIZATION_FAILED &&
          cp16 == nullptr);
    CHECK(fex_vkCreateCommandPool(dev16, &cpci16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateCommandPool(dev16, &cpci16, nullptr, &cp16) == VK_SUCCESS && cp16 != nullptr);

    // Null, count-bound, and wraparound guards for vkCmd* functions.
    VkCommandBufferAllocateInfo cbai16{0, nullptr, cp16, 0u, 1u};
    VkCommandBuffer cb16 = nullptr;
    CHECK(fex_vkAllocateCommandBuffers(dev16, &cbai16, &cb16) == VK_SUCCESS && cb16 != nullptr);
    VkCommandBufferBeginInfo cbbi16{};
    CHECK(fex_vkBeginCommandBuffer(cb16, &cbbi16) == VK_SUCCESS);

    fex_vkCmdBindPipeline(nullptr, VK_PIPELINE_BIND_POINT_GRAPHICS, nullptr);
    fex_vkCmdBeginRenderPass(nullptr, nullptr, 0u);
    fex_vkCmdBeginRenderPass(cb16, nullptr, 0u);

    VkDescriptorSet dsets16[2] = {nullptr, nullptr};
    fex_vkCmdBindDescriptorSets(nullptr, VK_PIPELINE_BIND_POINT_GRAPHICS, pl16, 0u, 2u, dsets16, 0u, nullptr);
    fex_vkCmdBindDescriptorSets(cb16, VK_PIPELINE_BIND_POINT_GRAPHICS, pl16, 0u, 2u, nullptr, 0u, nullptr);
    fex_vkCmdBindDescriptorSets(cb16, VK_PIPELINE_BIND_POINT_GRAPHICS, pl16, 0xFFFFFFFFu, 2u, dsets16, 0u, nullptr);
    fex_vkCmdBindDescriptorSets(cb16, VK_PIPELINE_BIND_POINT_GRAPHICS, pl16, 4u, 1u, dsets16, 0u, nullptr);

    VkViewport vp16{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
    fex_vkCmdSetViewport(nullptr, 0u, 1u, &vp16);
    fex_vkCmdSetViewport(cb16, 0u, 0u, &vp16);
    fex_vkCmdSetViewport(cb16, 0u, 1u, nullptr);
    fex_vkCmdSetViewport(cb16, 1u, 1u, &vp16);

    VkRect2D sc16{{0, 0}, {8u, 8u}};
    fex_vkCmdSetScissor(nullptr, 0u, 1u, &sc16);
    fex_vkCmdSetScissor(cb16, 0u, 0u, &sc16);
    fex_vkCmdSetScissor(cb16, 0u, 1u, nullptr);
    fex_vkCmdSetScissor(cb16, 1u, 1u, &sc16);

    // Wave 292: null, binding-bound, and offset-overflow guards for
    // DrawIndexed / BindVertexBuffers / BindIndexBuffer / CopyBuffer / CopyBufferToImage / CopyImageToBuffer.
    VkBufferCreateInfo bci16{};
    bci16.size = 256u;
    VkBuffer buf16 = nullptr;
    CHECK(fex_vkCreateBuffer(dev16, &bci16, nullptr, &buf16) == VK_SUCCESS && buf16 != nullptr);
    VkDeviceSize vb_off16 = 0u;
    fex_vkCmdBindVertexBuffers(nullptr, 0u, 1u, &buf16, &vb_off16);
    fex_vkCmdBindVertexBuffers(cb16, 0u, 1u, nullptr, &vb_off16);
    fex_vkCmdBindVertexBuffers(cb16, 32u, 1u, &buf16, &vb_off16);
    fex_vkCmdBindVertexBuffers(cb16, 0xFFFFFFFFu, 2u, &buf16, &vb_off16);
    fex_vkCmdBindIndexBuffer(nullptr, buf16, 0u, VK_INDEX_TYPE_UINT16);
    fex_vkCmdDrawIndexed(nullptr, 3u, 1u, 0u, 0, 0u);

    VkBufferCopy bc16_overflow{std::numeric_limits<uint64_t>::max() - 4u, 0u, 16u};
    fex_vkCmdCopyBuffer(cb16, nullptr, buf16, 1u, &bc16_overflow);
    fex_vkCmdCopyBuffer(cb16, buf16, nullptr, 1u, &bc16_overflow);
    fex_vkCmdCopyBuffer(cb16, buf16, buf16, 0u, &bc16_overflow);
    fex_vkCmdCopyBuffer(cb16, buf16, buf16, 1u, nullptr);
    fex_vkCmdCopyBuffer(cb16, buf16, buf16, 1u, &bc16_overflow);

    VkBufferImageCopy bic16_overflow{};
    bic16_overflow.bufferOffset = static_cast<VkDeviceSize>(std::numeric_limits<uint32_t>::max()) + 1ull;
    bic16_overflow.imageExtent = {8u, 8u, 1u};
    bic16_overflow.imageSubresource.layerCount = 1u;
    fex_vkCmdCopyBufferToImage(cb16, nullptr, img16, 0u, 1u, &bic16_overflow);
    fex_vkCmdCopyBufferToImage(cb16, buf16, nullptr, 0u, 1u, &bic16_overflow);
    fex_vkCmdCopyBufferToImage(cb16, buf16, img16, 0u, 1u, &bic16_overflow);
    fex_vkCmdCopyImageToBuffer(cb16, nullptr, 0u, buf16, 1u, &bic16_overflow);
    fex_vkCmdCopyImageToBuffer(cb16, img16, 0u, nullptr, 1u, &bic16_overflow);
    fex_vkCmdCopyImageToBuffer(cb16, img16, 0u, buf16, 1u, &bic16_overflow);

    // Wave 293: PipelineBarrier / ClearColorImage / ClearDepthStencilImage / ClearAttachments / Query guards.
    fex_vkCmdPipelineBarrier(nullptr, 0u, 0u, 0u, 0u, nullptr, 0u, nullptr, 0u, nullptr);
    VkClearColorValue cc16{};
    VkImageSubresourceRange rng16_empty{};
    fex_vkCmdClearColorImage(nullptr, img16, 0u, &cc16, 1u, &rng16_empty);
    fex_vkCmdClearColorImage(cb16, nullptr, 0u, &cc16, 1u, &rng16_empty);
    fex_vkCmdClearColorImage(cb16, img16, 0u, nullptr, 1u, &rng16_empty);
    fex_vkCmdClearColorImage(cb16, img16, 0u, &cc16, 0u, &rng16_empty);
    fex_vkCmdClearColorImage(cb16, img16, 0u, &cc16, 1u, nullptr);
    fex_vkCmdClearColorImage(cb16, img16, 0u, &cc16, 1u, &rng16_empty); // levelCount==0

    VkClearDepthStencilValue cds16{1.0f, 0u};
    fex_vkCmdClearDepthStencilImage(nullptr, img16, 0u, &cds16, 1u, &rng16_empty);
    fex_vkCmdClearDepthStencilImage(cb16, nullptr, 0u, &cds16, 1u, &rng16_empty);
    fex_vkCmdClearDepthStencilImage(cb16, img16, 0u, nullptr, 1u, &rng16_empty);
    fex_vkCmdClearDepthStencilImage(cb16, img16, 0u, &cds16, 0u, &rng16_empty);
    fex_vkCmdClearDepthStencilImage(cb16, img16, 0u, &cds16, 1u, nullptr);
    fex_vkCmdClearDepthStencilImage(cb16, img16, 0u, &cds16, 1u, &rng16_empty); // levelCount==0

    VkClearAttachment ca16{};
    VkClearRect cr16{};
    fex_vkCmdClearAttachments(nullptr, 1u, &ca16, 1u, &cr16);
    fex_vkCmdClearAttachments(cb16, 0u, &ca16, 1u, &cr16);
    fex_vkCmdClearAttachments(cb16, 1u, nullptr, 1u, &cr16);
    fex_vkCmdClearAttachments(cb16, 1u, &ca16, 0u, &cr16);
    fex_vkCmdClearAttachments(cb16, 1u, &ca16, 1u, nullptr);

    fex_vkCmdResetQueryPool(cb16, nullptr, 0u, 1u);
    fex_vkCmdBeginQuery(cb16, nullptr, 0u, 0u);
    fex_vkCmdEndQuery(cb16, nullptr, 0u);
    fex_vkCmdWriteTimestamp(cb16, 0u, nullptr, 0u);

    CHECK(fex_vkEndCommandBuffer(cb16) == VK_SUCCESS);
    mock.decoded.clear();
    VkQueue q16 = nullptr;
    fex_vkGetDeviceQueue(dev16, 0u, 0u, &q16);
    VkSubmitInfo si16{};
    si16.commandBufferCount = 1u;
    si16.pCommandBuffers = &cb16;
    CHECK(fex_vkQueueSubmit(q16, 1u, &si16, nullptr) == VK_SUCCESS);
    for (const auto& c : mock.decoded) {
      CHECK(c.type != FEX_GPU_VK_CMD_BIND_PIPELINE &&
            c.type != FEX_GPU_VK_CMD_BEGIN_RENDER_PASS &&
            c.type != FEX_GPU_VK_CMD_BEGIN_RENDER_PASS_MRT &&
            c.type != FEX_GPU_VK_CMD_BEGIN_RENDERING &&
            c.type != FEX_GPU_VK_CMD_BIND_BIND_GROUP &&
            c.type != FEX_GPU_VK_CMD_SET_VIEWPORT &&
            c.type != FEX_GPU_VK_CMD_SET_SCISSOR &&
            c.type != FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS &&
            c.type != FEX_GPU_VK_CMD_BIND_INDEX_BUFFER &&
            c.type != FEX_GPU_VK_CMD_DRAW_INDEXED &&
            c.type != FEX_GPU_VK_CMD_COPY_BUFFER &&
            c.type != FEX_GPU_VK_CMD_COPY_BUFFER_TO_IMAGE &&
            c.type != FEX_GPU_VK_CMD_COPY_IMAGE_TO_BUFFER &&
            c.type != FEX_GPU_VK_CMD_CLEAR_COLOR_IMAGE &&
            c.type != FEX_GPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE &&
            c.type != FEX_GPU_VK_CMD_CLEAR_ATTACHMENTS &&
            c.type != FEX_GPU_VK_CMD_QUERY_OP);
    }
    VkQueryPoolCreateInfo qpci16{0, nullptr, 0u, 0u, 2u, 0u};
    VkQueryPool qp16 = nullptr;
    CHECK(fex_vkCreateQueryPool(dev16, &qpci16, nullptr, &qp16) == VK_SUCCESS && qp16 != nullptr);
    uint64_t qdata16[2] = {0u, 0u};
    CHECK(fex_vkGetQueryPoolResults(dev16, qp16, std::numeric_limits<uint32_t>::max(), 2u,
                                    sizeof(qdata16), qdata16, sizeof(uint64_t), 0x1u) == VK_SUCCESS);
    fex_vkDestroyQueryPool(dev16, qp16, nullptr);

    // Wave 294: QueueSubmit, QueueWaitIdle, DeviceWaitIdle, WaitForFences, ResetFences, CreateFence, GetFenceStatus guards.
    VkSubmitInfo si16_bad{};
    CHECK(fex_vkQueueSubmit(nullptr, 0u, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkQueueSubmit(q16, 1u, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkQueueSubmit(q16, 0u, &si16_bad, nullptr) == VK_SUCCESS);
    CHECK(fex_vkQueueWaitIdle(nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkDeviceWaitIdle(nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    VkFence f16 = reinterpret_cast<VkFence>(0x1);
    CHECK(fex_vkCreateFence(nullptr, nullptr, nullptr, &f16) == VK_ERROR_INITIALIZATION_FAILED &&
          f16 == nullptr);
    CHECK(fex_vkCreateFence(dev16, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateFence(dev16, nullptr, nullptr, &f16) == VK_SUCCESS && f16 != nullptr);
    CHECK(fex_vkGetFenceStatus(nullptr, f16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkGetFenceStatus(dev16, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkWaitForFences(dev16, 1u, nullptr, VK_TRUE, 0ull) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkWaitForFences(nullptr, 1u, &f16, VK_TRUE, 0ull) == VK_TIMEOUT);
    CHECK(fex_vkResetFences(nullptr, 1u, &f16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkResetFences(dev16, 1u, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkResetFences(dev16, 0u, nullptr) == VK_SUCCESS);
    fex_vkDestroyFence(dev16, f16, nullptr);

    // Wave 295: CreateSwapchainKHR, GetSwapchainImagesKHR, AcquireNextImageKHR, QueuePresentKHR, and Destroy* null guards.
    VkSwapchainCreateInfoKHR scci16{};
    scci16.minImageCount = 2u;
    scci16.imageExtent = {64u, 64u};
    VkSwapchainKHR swapchain16 = reinterpret_cast<VkSwapchainKHR>(0x1);
    CHECK(fex_vkCreateSwapchainKHR(nullptr, &scci16, nullptr, &swapchain16) == VK_ERROR_INITIALIZATION_FAILED &&
          swapchain16 == nullptr);
    swapchain16 = reinterpret_cast<VkSwapchainKHR>(0x1);
    CHECK(fex_vkCreateSwapchainKHR(dev16, nullptr, nullptr, &swapchain16) == VK_ERROR_INITIALIZATION_FAILED &&
          swapchain16 == nullptr);
    CHECK(fex_vkCreateSwapchainKHR(dev16, &scci16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateSwapchainKHR(dev16, &scci16, nullptr, &swapchain16) == VK_SUCCESS && swapchain16 != nullptr);

    uint32_t sc_cnt16 = 0u;
    CHECK(fex_vkGetSwapchainImagesKHR(nullptr, swapchain16, &sc_cnt16, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkGetSwapchainImagesKHR(dev16, nullptr, &sc_cnt16, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkGetSwapchainImagesKHR(dev16, swapchain16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkImage sc_img16 = nullptr;
    sc_cnt16 = 1u;
    CHECK(fex_vkGetSwapchainImagesKHR(dev16, swapchain16, &sc_cnt16, &sc_img16) == VK_INCOMPLETE && sc_cnt16 == 1u);

    uint32_t acq_idx16 = 99u;
    CHECK(fex_vkAcquireNextImageKHR(nullptr, swapchain16, 0ull, nullptr, nullptr, &acq_idx16) ==
              VK_ERROR_INITIALIZATION_FAILED &&
          acq_idx16 == 0u);
    acq_idx16 = 99u;
    CHECK(fex_vkAcquireNextImageKHR(dev16, nullptr, 0ull, nullptr, nullptr, &acq_idx16) ==
              VK_ERROR_INITIALIZATION_FAILED &&
          acq_idx16 == 0u);
    CHECK(fex_vkAcquireNextImageKHR(dev16, swapchain16, 0ull, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    VkSwapchainKHR null_sc16 = nullptr;
    VkResult pres_res16 = VK_SUCCESS;
    VkPresentInfoKHR pi16_null{};
    pi16_null.swapchainCount = 1u;
    pi16_null.pSwapchains = &null_sc16;
    pi16_null.pResults = &pres_res16;
    CHECK(fex_vkQueuePresentKHR(q16, &pi16_null) == VK_ERROR_INITIALIZATION_FAILED &&
          pres_res16 == VK_ERROR_INITIALIZATION_FAILED);

    // Swapchain images remain owned by the swapchain even if a caller passes one to DestroyImage.
    fex_vkDestroyImage(dev16, sc_img16, nullptr);
    fex_vkDestroySwapchainKHR(dev16, swapchain16, nullptr);
    fex_vkDestroySwapchainKHR(dev16, nullptr, nullptr);
    fex_vkDestroyBuffer(dev16, nullptr, nullptr);
    fex_vkDestroyImage(dev16, nullptr, nullptr);
    fex_vkDestroyFence(dev16, nullptr, nullptr);
    fex_vkDestroySemaphore(dev16, nullptr, nullptr);
    fex_vkDestroyDevice(nullptr, nullptr);

    // Wave 296: AllocateMemory, MapMemory, UnmapMemory, FreeMemory null/bounds/overflow guards.
    VkMemoryAllocateInfo mai16{};
    mai16.allocationSize = 256u;
    VkDeviceMemory mem16 = reinterpret_cast<VkDeviceMemory>(0x1);
    CHECK(fex_vkAllocateMemory(nullptr, &mai16, nullptr, &mem16) == VK_ERROR_INITIALIZATION_FAILED &&
          mem16 == nullptr);
    mem16 = reinterpret_cast<VkDeviceMemory>(0x1);
    CHECK(fex_vkAllocateMemory(dev16, nullptr, nullptr, &mem16) == VK_ERROR_INITIALIZATION_FAILED &&
          mem16 == nullptr);
    CHECK(fex_vkAllocateMemory(dev16, &mai16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkMemoryAllocateInfo mai16_zero{};
    mai16_zero.allocationSize = 0u;
    mem16 = reinterpret_cast<VkDeviceMemory>(0x1);
    CHECK(fex_vkAllocateMemory(dev16, &mai16_zero, nullptr, &mem16) == VK_ERROR_INITIALIZATION_FAILED &&
          mem16 == nullptr);
    CHECK(fex_vkAllocateMemory(dev16, &mai16, nullptr, &mem16) == VK_SUCCESS && mem16 != nullptr);

    void* map16 = reinterpret_cast<void*>(0x1);
    CHECK(fex_vkMapMemory(nullptr, mem16, 0u, 64u, 0u, &map16) == VK_ERROR_INITIALIZATION_FAILED &&
          map16 == nullptr);
    map16 = reinterpret_cast<void*>(0x1);
    CHECK(fex_vkMapMemory(dev16, nullptr, 0u, 64u, 0u, &map16) == VK_ERROR_INITIALIZATION_FAILED &&
          map16 == nullptr);
    CHECK(fex_vkMapMemory(dev16, mem16, 0u, 64u, 0u, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    map16 = reinterpret_cast<void*>(0x1);
    CHECK(fex_vkMapMemory(dev16, mem16, 0u, 0u, 0u, &map16) == VK_ERROR_INITIALIZATION_FAILED &&
          map16 == nullptr);
    map16 = reinterpret_cast<void*>(0x1);
    CHECK(fex_vkMapMemory(dev16, mem16, 256u, VK_WHOLE_SIZE, 0u, &map16) == VK_ERROR_INITIALIZATION_FAILED &&
          map16 == nullptr);
    map16 = reinterpret_cast<void*>(0x1);
    CHECK(fex_vkMapMemory(dev16, mem16, 128u, std::numeric_limits<VkDeviceSize>::max() - 10u, 0u, &map16) ==
              VK_ERROR_INITIALIZATION_FAILED &&
          map16 == nullptr);
    map16 = reinterpret_cast<void*>(0x1);
    CHECK(fex_vkMapMemory(dev16, mem16, 128u, 200u, 0u, &map16) == VK_ERROR_INITIALIZATION_FAILED &&
          map16 == nullptr);
    CHECK(fex_vkMapMemory(dev16, mem16, 128u, VK_WHOLE_SIZE, 0u, &map16) == VK_SUCCESS && map16 != nullptr);
    fex_vkUnmapMemory(nullptr, mem16);
    fex_vkUnmapMemory(dev16, nullptr);
    fex_vkFreeMemory(dev16, mem16, nullptr);
    fex_vkFreeMemory(dev16, nullptr, nullptr);

    // Wave 297: CreateDevice, GetDeviceQueue, CreateImageView, CreateSampler, CreateSemaphore,
    // GetSemaphoreCounterValue, SignalSemaphore, WaitSemaphores null & error-return guards.
    VkDevice bad_dev16 = reinterpret_cast<VkDevice>(0x1);
    CHECK(fex_vkCreateDevice(nullptr, nullptr, nullptr, &bad_dev16) == VK_ERROR_INITIALIZATION_FAILED &&
          bad_dev16 == nullptr);
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkQueue bad_q16 = reinterpret_cast<VkQueue>(0x1);
    fex_vkGetDeviceQueue(nullptr, 0u, 0u, &bad_q16);
    CHECK(bad_q16 == nullptr);

    VkImageView bad_iv16 = reinterpret_cast<VkImageView>(0x1);
    CHECK(fex_vkCreateImageView(nullptr, &ivci, nullptr, &bad_iv16) == VK_ERROR_INITIALIZATION_FAILED &&
          bad_iv16 == nullptr);
    bad_iv16 = reinterpret_cast<VkImageView>(0x1);
    CHECK(fex_vkCreateImageView(dev16, nullptr, nullptr, &bad_iv16) == VK_ERROR_INITIALIZATION_FAILED &&
          bad_iv16 == nullptr);

    VkSamplerCreateInfo smp_ci16{};
    VkSampler smp16 = reinterpret_cast<VkSampler>(0x1);
    CHECK(fex_vkCreateSampler(nullptr, &smp_ci16, nullptr, &smp16) == VK_ERROR_INITIALIZATION_FAILED &&
          smp16 == nullptr);
    smp16 = reinterpret_cast<VkSampler>(0x1);
    CHECK(fex_vkCreateSampler(dev16, nullptr, nullptr, &smp16) == VK_ERROR_INITIALIZATION_FAILED &&
          smp16 == nullptr);
    CHECK(fex_vkCreateSampler(dev16, &smp_ci16, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateSampler(dev16, &smp_ci16, nullptr, &smp16) == VK_SUCCESS && smp16 != nullptr);
    fex_vkDestroySampler(dev16, smp16, nullptr);

    VkSemaphore sem16 = reinterpret_cast<VkSemaphore>(0x1);
    CHECK(fex_vkCreateSemaphore(nullptr, nullptr, nullptr, &sem16) == VK_ERROR_INITIALIZATION_FAILED &&
          sem16 == nullptr);
    CHECK(fex_vkCreateSemaphore(dev16, nullptr, nullptr, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkCreateSemaphore(dev16, nullptr, nullptr, &sem16) == VK_SUCCESS && sem16 != nullptr);

    uint64_t sem_val16 = 99ull;
    CHECK(fex_vkGetSemaphoreCounterValue(nullptr, sem16, &sem_val16) == VK_ERROR_INITIALIZATION_FAILED &&
          sem_val16 == 0ull);
    sem_val16 = 99ull;
    CHECK(fex_vkGetSemaphoreCounterValue(dev16, nullptr, &sem_val16) == VK_ERROR_INITIALIZATION_FAILED &&
          sem_val16 == 0ull);
    CHECK(fex_vkGetSemaphoreCounterValue(dev16, sem16, nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    VkSemaphoreSignalInfo ssi16{0, nullptr, sem16, 1ull};
    CHECK(fex_vkSignalSemaphore(nullptr, &ssi16) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkSignalSemaphore(dev16, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkSemaphoreSignalInfo ssi16_null_sem{0, nullptr, nullptr, 1ull};
    CHECK(fex_vkSignalSemaphore(dev16, &ssi16_null_sem) == VK_ERROR_INITIALIZATION_FAILED);

    CHECK(fex_vkWaitSemaphores(dev16, nullptr, 0ull) == VK_ERROR_INITIALIZATION_FAILED);
    VkSemaphoreWaitInfo swi16_zero{0, nullptr, 0u, 0u, nullptr, nullptr};
    CHECK(fex_vkWaitSemaphores(dev16, &swi16_zero, 0ull) == VK_SUCCESS);
    VkSemaphoreWaitInfo swi16_bad{0, nullptr, 0u, 1u, nullptr, nullptr};
    CHECK(fex_vkWaitSemaphores(dev16, &swi16_bad, 0ull) == VK_ERROR_INITIALIZATION_FAILED);
    fex_vkDestroySemaphore(dev16, sem16, nullptr);

    // Wave 300: CmdUpdateBuffer 32-bit truncation, BindBufferMemory2/BindImageMemory2, GetDeviceQueue2 guards.
    const uint32_t upd_data16 = 0x12345678u;
    fex_vkCmdUpdateBuffer(cb16, buf16, 0u, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 4ull,
                          &upd_data16);
    fex_vkCmdUpdateBuffer(cb16, buf16, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 4ull, 4u,
                          &upd_data16);
    CHECK(fex_vkBindBufferMemory2(nullptr, 0u, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindBufferMemory2(dev16, 1u, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindImageMemory2(nullptr, 0u, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(fex_vkBindImageMemory2(dev16, 1u, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
    VkQueue q2_16 = reinterpret_cast<VkQueue>(0x1);
    fex_vkGetDeviceQueue2(dev16, nullptr, &q2_16);
    CHECK(q2_16 == nullptr);

    // Wave 330: coherent readback range tracking & non-clobbering fence poll.
    CHECK(fex_vkGetQueueDevice(nullptr) == nullptr);
    VkQueue q_sync16 = nullptr;
    fex_vkGetDeviceQueue(dev16, 0u, 0u, &q_sync16);
    CHECK(fex_vkGetQueueDevice(q_sync16) == dev16);

    FexVkReadbackSyncRange drained16[4]{};
    CHECK(fex_vkDrainReadbackSyncRanges(nullptr, drained16, 4u) == 0u);
    CHECK(fex_vkDrainReadbackSyncRanges(dev16, nullptr, 4u) == 0u);
    CHECK(fex_vkDrainReadbackSyncRanges(dev16, drained16, 0u) == 0u);

    VkMemoryAllocateInfo mai_sync16{0, nullptr, 4096u, 0u};
    VkDeviceMemory mem_sync16 = nullptr;
    CHECK(fex_vkAllocateMemory(dev16, &mai_sync16, nullptr, &mem_sync16) == VK_SUCCESS);
    VkBufferCreateInfo bci_sync16{0, nullptr, 0u, 256u, 0x3u, 0u, 0u, nullptr};
    VkBuffer buf_sync16 = nullptr;
    CHECK(fex_vkCreateBuffer(dev16, &bci_sync16, nullptr, &buf_sync16) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev16, buf_sync16, mem_sync16, 0u) == VK_SUCCESS);
    void* mapped_sync16 = nullptr;
    CHECK(fex_vkMapMemory(dev16, mem_sync16, 0u, 256u, 0u, &mapped_sync16) == VK_SUCCESS);
    std::memset(mapped_sync16, 0x5A, 64u);

    VkCommandBufferBeginInfo cbbi_sync16{0, nullptr, 0u, nullptr};
    CHECK(fex_vkBeginCommandBuffer(cb16, &cbbi_sync16) == VK_SUCCESS);
    const uint32_t upd_sync16 = 0xCAFEBABEu;
    fex_vkCmdUpdateBuffer(cb16, buf_sync16, 64u, sizeof(upd_sync16), &upd_sync16);
    CHECK(fex_vkEndCommandBuffer(cb16) == VK_SUCCESS);
    // Recording alone must not enqueue any readback sync ranges or clobber mapped CPU bytes.
    CHECK(fex_vkDrainReadbackSyncRanges(dev16, drained16, 4u) == 0u);
    CHECK(static_cast<const uint8_t*>(mapped_sync16)[0] == 0x5Au);

    // Resetting command buffer drops pending recorded writes before submit.
    CHECK(fex_vkResetCommandBuffer(cb16, 0u) == VK_SUCCESS);
    VkFenceCreateInfo fci_sync16{0, nullptr, 1u /* SIGNALED */};
    VkFence fence_sync16 = nullptr;
    CHECK(fex_vkCreateFence(dev16, &fci_sync16, nullptr, &fence_sync16) == VK_SUCCESS);
    CHECK(fex_vkGetFenceStatus(dev16, fence_sync16) == VK_SUCCESS);
    CHECK(fex_vkDrainReadbackSyncRanges(dev16, drained16, 4u) == 0u);
    CHECK(static_cast<const uint8_t*>(mapped_sync16)[0] == 0x5Au);

    fex_vkDestroyFence(dev16, fence_sync16, nullptr);
    fex_vkUnmapMemory(dev16, mem_sync16);
    fex_vkDestroyBuffer(dev16, buf_sync16, nullptr);
    fex_vkFreeMemory(dev16, mem_sync16, nullptr);

    fex_vkDestroyBuffer(dev16, buf16, nullptr);
    fex_vkFreeCommandBuffers(dev16, cp16, 1u, &cb16);
    fex_vkDestroyCommandPool(dev16, cp16, nullptr);

    fex_vkDestroyFramebuffer(dev16, fb16, nullptr);
    fex_vkDestroyImageView(dev16, iv16, nullptr);
    fex_vkDestroyImage(dev16, img16, nullptr);

    // Wave 347: image/memory bidirectional unbind prevents UAF regardless of destroy order.
    {
      VkImageCreateInfo ici_uaf{};
      ici_uaf.extent = {4u, 4u, 1u};
      ici_uaf.mipLevels = 1u;
      ici_uaf.arrayLayers = 1u;
      ici_uaf.format = 37u;
      VkImage img_uaf1 = nullptr;
      VkImage img_uaf2 = nullptr;
      CHECK(fex_vkCreateImage(dev16, &ici_uaf, nullptr, &img_uaf1) == VK_SUCCESS);
      CHECK(fex_vkCreateImage(dev16, &ici_uaf, nullptr, &img_uaf2) == VK_SUCCESS);

      VkMemoryAllocateInfo mai_uaf{0, nullptr, 4096u, 0u};
      VkDeviceMemory mem_uaf1 = nullptr;
      VkDeviceMemory mem_uaf2 = nullptr;
      CHECK(fex_vkAllocateMemory(dev16, &mai_uaf, nullptr, &mem_uaf1) == VK_SUCCESS);
      CHECK(fex_vkAllocateMemory(dev16, &mai_uaf, nullptr, &mem_uaf2) == VK_SUCCESS);

      CHECK(fex_vkBindImageMemory(dev16, img_uaf1, mem_uaf1, 0u) == VK_SUCCESS);
      CHECK(fex_vkBindImageMemory(dev16, img_uaf2, mem_uaf2, 0u) == VK_SUCCESS);

      // Case 1: destroy image before freeing memory, then upload to memory.
      fex_vkDestroyImage(dev16, img_uaf1, nullptr);
      uint8_t upload_bytes[16]{1u, 2u, 3u, 4u};
      CHECK(fex_vkUploadMappedRange(dev16, mem_uaf1, 0u, sizeof(upload_bytes), upload_bytes) == VK_SUCCESS);
      fex_vkFreeMemory(dev16, mem_uaf1, nullptr);

      // Case 2: free memory before destroying image.
      fex_vkFreeMemory(dev16, mem_uaf2, nullptr);
      fex_vkDestroyImage(dev16, img_uaf2, nullptr);
    }

    fex_vkDestroyRenderPass(dev16, rp16, nullptr);
    fex_vkDestroyPipelineLayout(dev16, pl16, nullptr);
    fex_vkDestroyDescriptorSetLayout(dev16, dsl16, nullptr);
    fex_vkDestroyShaderModule(dev16, sm16, nullptr);
    fex_vkDestroyDevice(dev16, nullptr);
  }

  fex_vkDestroySurfaceKHR(inst, surface, nullptr);
  fex_vkDestroyInstance(inst, nullptr);

  // Wave 352: VulkanGuestMapAlloc.h alignment/overflow guards and alloc/free lifecycle.
  {
    CHECK(AlignGuestVkMapLen(0u) == 4096u);
    CHECK(AlignGuestVkMapLen(1u) == 4096u);
    CHECK(AlignGuestVkMapLen(4096u) == 4096u);
    CHECK(AlignGuestVkMapLen(4097u) == 8192u);
    CHECK(AlignGuestVkMapLen(SIZE_MAX) == 0u);
    CHECK(AlignGuestVkMapLen(SIZE_MAX - 4094u) == 0u);
    CHECK(AlignGuestVkMapLen(SIZE_MAX - 4095u) == (SIZE_MAX - 4095u));

    size_t mmap_len = 123u;
    bool used_mmap = true;
    CHECK(AllocGuestVkMapBuffer(SIZE_MAX, &mmap_len, &used_mmap) == nullptr);
    CHECK(mmap_len == 0u);
    CHECK(used_mmap == false);

    void* map_buf = AllocGuestVkMapBuffer(4096u, &mmap_len, &used_mmap);
    CHECK(map_buf != nullptr);
    CHECK(mmap_len == 4096u);
    CHECK(used_mmap == true);
    static_cast<uint8_t*>(map_buf)[0] = 0x5Au;
    static_cast<uint8_t*>(map_buf)[4095] = 0xA5u;
    FreeGuestVkMapBuffer(map_buf, mmap_len, used_mmap);
    FreeGuestVkMapBuffer(nullptr, 0u, false);
  }

  // Wave 352: VulkanDirtyPageDiff.h boundary cases (null/zero, partial tail page, disjoint runs, upload failure).
  {
    uint8_t dummy = 0u;
    uint32_t dirty_pages = 99u;
    uint32_t upload_calls = 99u;
    CHECK(FlushDirtyPageRuns4K(nullptr, &dummy, 4096u, [](size_t, size_t) { return true; },
                               &dirty_pages, &upload_calls) == 0u);
    CHECK(dirty_pages == 0u && upload_calls == 0u);

    dirty_pages = 99u;
    upload_calls = 99u;
    CHECK(FlushDirtyPageRuns4K(&dummy, nullptr, 4096u, [](size_t, size_t) { return true; },
                               &dirty_pages, &upload_calls) == 0u);
    CHECK(dirty_pages == 0u && upload_calls == 0u);

    dirty_pages = 99u;
    upload_calls = 99u;
    CHECK(FlushDirtyPageRuns4K(&dummy, &dummy, 0u, [](size_t, size_t) { return true; },
                               &dirty_pages, &upload_calls) == 0u);
    CHECK(dirty_pages == 0u && upload_calls == 0u);

    constexpr size_t kPartialTotal = 3u * kVulkanGuestDirtyPageSize + 512u;
    std::vector<uint8_t> guest(kPartialTotal, 0u);
    std::vector<uint8_t> shadow(kPartialTotal, 0u);
    guest[10u] = 1u;
    guest[kVulkanGuestDirtyPageSize + 20u] = 2u;
    guest[3u * kVulkanGuestDirtyPageSize + 100u] = 3u;

    struct RunRecord {
      size_t off;
      size_t sz;
    };
    std::vector<RunRecord> runs;
    const uint64_t fail_bytes = FlushDirtyPageRuns4K(
        guest.data(), shadow.data(), kPartialTotal,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return false;
        },
        &dirty_pages, &upload_calls);
    CHECK(fail_bytes == 0u);
    CHECK(dirty_pages == 3u);
    CHECK(upload_calls == 2u);
    CHECK(runs.size() == 2u);
    CHECK(runs[0].off == 0u && runs[0].sz == 2u * kVulkanGuestDirtyPageSize);
    CHECK(runs[1].off == 3u * kVulkanGuestDirtyPageSize && runs[1].sz == 512u);
    // Failed upload must not advance shadow bytes.
    CHECK(shadow[10u] == 0u && shadow[3u * kVulkanGuestDirtyPageSize + 100u] == 0u);

    runs.clear();
    const uint64_t ok_bytes = FlushDirtyPageRuns4K(
        guest.data(), shadow.data(), kPartialTotal,
        [&](size_t off, size_t sz) {
          runs.push_back({off, sz});
          return true;
        },
        &dirty_pages, &upload_calls);
    CHECK(ok_bytes == 2u * kVulkanGuestDirtyPageSize + 512u);
    CHECK(dirty_pages == 3u);
    CHECK(upload_calls == 2u);
    CHECK(std::memcmp(guest.data(), shadow.data(), kPartialTotal) == 0);
  }

  // Wave 357: Concurrent resource creation/destruction & memory unbind safety
  {
    fex::vk::ResetVulkanBridgeForTesting();
    VkInstance conc_inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &conc_inst) == VK_SUCCESS);
    uint32_t pd_cnt = 1u;
    VkPhysicalDevice conc_phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(conc_inst, &pd_cnt, &conc_phys) == VK_SUCCESS);
    VkDevice conc_dev = nullptr;
    CHECK(fex_vkCreateDevice(conc_phys, nullptr, nullptr, &conc_dev) == VK_SUCCESS);

    VkMemoryAllocateInfo mai{};
    mai.allocationSize = 65536u;
    VkDeviceMemory shared_mem = nullptr;
    CHECK(fex_vkAllocateMemory(conc_dev, &mai, nullptr, &shared_mem) == VK_SUCCESS);

    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&]() {
        for (int i = 0; i < 40; ++i) {
          VkFenceCreateInfo fci{};
          VkFence fence = nullptr;
          CHECK(fex_vkCreateFence(conc_dev, &fci, nullptr, &fence) == VK_SUCCESS);
          fex_vkDestroyFence(conc_dev, fence, nullptr);

          VkSemaphoreCreateInfo sci{};
          VkSemaphore sem = nullptr;
          CHECK(fex_vkCreateSemaphore(conc_dev, &sci, nullptr, &sem) == VK_SUCCESS);
          fex_vkDestroySemaphore(conc_dev, sem, nullptr);

          VkBufferCreateInfo bci{};
          bci.size = 256u;
          bci.usage = 0x1u;
          VkBuffer buf = nullptr;
          CHECK(fex_vkCreateBuffer(conc_dev, &bci, nullptr, &buf) == VK_SUCCESS);
          CHECK(fex_vkBindBufferMemory(conc_dev, buf, shared_mem, 0u) == VK_SUCCESS);
          fex_vkDestroyBuffer(conc_dev, buf, nullptr);
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }

    fex_vkFreeMemory(conc_dev, shared_mem, nullptr);
    fex_vkDestroyDevice(conc_dev, nullptr);
    fex_vkDestroyInstance(conc_inst, nullptr);
  }

  // Wave 360: Repeated fex_vkUploadMappedRange across multiple bound buffers reuses scratch runs cleanly.
  {
    fex::vk::ResetVulkanBridgeForTesting();
    MockVkGpuState upload_mock{};
    FexGpuHostDispatch upload_dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &upload_mock,
    };
    fex_gpu_set_host_dispatch(&upload_dispatch);

    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &inst) == VK_SUCCESS);
    uint32_t pd_cnt = 1u;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &pd_cnt, &phys) == VK_SUCCESS);
    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev) == VK_SUCCESS);

    VkMemoryAllocateInfo mai{};
    mai.allocationSize = 16384u;
    VkDeviceMemory mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS);

    VkBufferCreateInfo bci{};
    bci.size = 4096u;
    bci.usage = 0x1u;
    VkBuffer buf0 = nullptr;
    VkBuffer buf1 = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf0) == VK_SUCCESS);
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf1) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf0, mem, 0u) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf1, mem, 8192u) == VK_SUCCESS);

    std::vector<uint8_t> src0(16384u, 0u);
    src0[100u] = 0x5Au;
    src0[8192u + 200u] = 0xA5u;
    CHECK(fex_vkUploadMappedRange(dev, mem, 0u, src0.size(), src0.data()) == VK_SUCCESS);

    // Second upload with no changes must enqueue 0 new uploads.
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    const size_t before_cmds = upload_mock.decoded.size();
    CHECK(fex_vkUploadMappedRange(dev, mem, 0u, src0.size(), src0.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    size_t upload_cmds = 0;
    for (size_t i = before_cmds; i < upload_mock.decoded.size(); ++i) {
      if (upload_mock.decoded[i].type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
        ++upload_cmds;
      }
    }
    CHECK(upload_cmds == 0u);

    // Third upload modifying only buf1 must upload only buf1.
    src0[8192u + 201u] = 0x77u;
    const size_t before_cmds2 = upload_mock.decoded.size();
    CHECK(fex_vkUploadMappedRange(dev, mem, 0u, src0.size(), src0.data()) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    size_t upload_cmds2 = 0;
    for (size_t i = before_cmds2; i < upload_mock.decoded.size(); ++i) {
      if (upload_mock.decoded[i].type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
        ++upload_cmds2;
      }
    }
    CHECK(upload_cmds2 == 1u);

    fex_vkDestroyBuffer(dev, buf1, nullptr);
    fex_vkDestroyBuffer(dev, buf0, nullptr);
    fex_vkFreeMemory(dev, mem, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // Wave 366: fex_vkQueueSubmit2 stack fast-path (submitCount == 1) and >8 cmdbuf fallback.
  {
    fex::vk::ResetVulkanBridgeForTesting();
    MockVkGpuState s2_mock{};
    FexGpuHostDispatch s2_dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &s2_mock,
    };
    fex_gpu_set_host_dispatch(&s2_dispatch);

    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &inst) == VK_SUCCESS);
    uint32_t pd_cnt = 1u;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &pd_cnt, &phys) == VK_SUCCESS);
    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev) == VK_SUCCESS);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);

    VkCommandPool pool = nullptr;
    VkCommandPoolCreateInfo cpci{};
    CHECK(fex_vkCreateCommandPool(dev, &cpci, nullptr, &pool) == VK_SUCCESS);
    VkCommandBuffer cbs[10]{};
    VkCommandBufferAllocateInfo cbai{};
    cbai.commandPool = pool;
    cbai.commandBufferCount = 10u;
    CHECK(fex_vkAllocateCommandBuffers(dev, &cbai, cbs) == VK_SUCCESS);
    for (int i = 0; i < 10; ++i) {
      VkCommandBufferBeginInfo bi{};
      CHECK(fex_vkBeginCommandBuffer(cbs[i], &bi) == VK_SUCCESS);
      CHECK(fex_vkEndCommandBuffer(cbs[i]) == VK_SUCCESS);
    }

    VkSemaphoreTypeCreateInfo stci{};
    stci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0ull;
    VkSemaphoreCreateInfo sci{};
    sci.pNext = &stci;
    VkSemaphore tsem = nullptr;
    CHECK(fex_vkCreateSemaphore(dev, &sci, nullptr, &tsem) == VK_SUCCESS);

    VkFence fence = nullptr;
    VkFenceCreateInfo fci{};
    CHECK(fex_vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS);

    VkCommandBufferSubmitInfo cb_info{};
    cb_info.commandBuffer = cbs[0];
    VkSemaphoreSubmitInfo sig_info{};
    sig_info.semaphore = tsem;
    sig_info.value = 5ull;
    VkSubmitInfo2 sub1{};
    sub1.commandBufferInfoCount = 1u;
    sub1.pCommandBufferInfos = &cb_info;
    sub1.signalSemaphoreInfoCount = 1u;
    sub1.pSignalSemaphoreInfos = &sig_info;
    CHECK(fex_vkQueueSubmit2(q, 1u, &sub1, fence) == VK_SUCCESS);
    CHECK(fex_vkGetFenceStatus(dev, fence) == VK_SUCCESS);
    uint64_t sem_val = 0ull;
    CHECK(fex_vkGetSemaphoreCounterValue(dev, tsem, &sem_val) == VK_SUCCESS && sem_val == 5ull);

    // >8 command buffers falls back cleanly to vector path.
    VkCommandBufferSubmitInfo cb_infos10[10]{};
    for (int i = 0; i < 10; ++i) {
      cb_infos10[i].commandBuffer = cbs[i];
    }
    VkSubmitInfo2 sub10{};
    sub10.commandBufferInfoCount = 10u;
    sub10.pCommandBufferInfos = cb_infos10;
    CHECK(fex_vkResetFences(dev, 1u, &fence) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit2(q, 1u, &sub10, fence) == VK_SUCCESS);
    CHECK(fex_vkGetFenceStatus(dev, fence) == VK_SUCCESS);

    fex_vkDestroyFence(dev, fence, nullptr);
    fex_vkDestroySemaphore(dev, tsem, nullptr);
    fex_vkFreeCommandBuffers(dev, pool, 10u, cbs);
    fex_vkDestroyCommandPool(dev, pool, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // Wave 367: DXVK 2.4.1 D3D8/D3D9 format properties (BC1-BC3 & 16-bit packed) and dynamic state/draw ops.
  {
    fex::vk::ResetVulkanBridgeForTesting();
    MockVkGpuState d3d8_mock{};
    FexGpuHostDispatch d3d8_dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &d3d8_mock,
    };
    fex_gpu_set_host_dispatch(&d3d8_dispatch);

    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &inst) == VK_SUCCESS);
    uint32_t pd_cnt = 1u;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &pd_cnt, &phys) == VK_SUCCESS);

    for (uint32_t bc_fmt : {131u, 132u, 133u, 134u, 135u, 136u, 137u, 138u}) {
      VkFormatProperties fp{};
      fex_vkGetPhysicalDeviceFormatProperties(phys, bc_fmt, &fp);
      CHECK(fp.linearTilingFeatures == 0u);
      CHECK(fp.optimalTilingFeatures == 0xD001u);
      CHECK(fp.bufferFeatures == 0u);
    }
    for (uint32_t fmt16 : {2u, 3u, 4u, 5u, 6u, 7u, 8u, 1000340000u, 1000340001u, 1000470000u, 1000470001u}) {
      VkFormatProperties fp{};
      fex_vkGetPhysicalDeviceFormatProperties(phys, fmt16, &fp);
      CHECK(fp.linearTilingFeatures == 0xDD87u);
      CHECK(fp.optimalTilingFeatures == 0xDD87u);
      CHECK(fp.bufferFeatures == 0u);

      VkPhysicalDeviceImageFormatInfo2 if_info_ok{0, nullptr, fmt16, 1u, 0u, 0x04u, 0u};
      VkImageFormatProperties2 if_props_ok{0, nullptr, {}};
      CHECK(fex_vkGetPhysicalDeviceImageFormatProperties2(phys, &if_info_ok, &if_props_ok) == VK_SUCCESS);
    }
    for (uint32_t unsup_fmt : {23u, 30u, 70u}) {
      VkFormatProperties fp{};
      fex_vkGetPhysicalDeviceFormatProperties(phys, unsup_fmt, &fp);
      CHECK(fp.linearTilingFeatures == 0u);
      CHECK(fp.optimalTilingFeatures == 0u);
      CHECK(fp.bufferFeatures == 0u);

      VkPhysicalDeviceImageFormatInfo2 if_info_bad{0, nullptr, unsup_fmt, 1u, 0u, 0x04u, 0u};
      VkImageFormatProperties2 if_props_bad{0, nullptr, {}};
      CHECK(fex_vkGetPhysicalDeviceImageFormatProperties2(phys, &if_info_bad, &if_props_bad) == -11);
    }
    for (uint32_t vtx_fmt : {77u, 91u, 106u}) {
      VkFormatProperties fp{};
      fex_vkGetPhysicalDeviceFormatProperties(phys, vtx_fmt, &fp);
      CHECK(fp.linearTilingFeatures == 0u);
      CHECK(fp.optimalTilingFeatures == 0u);
      CHECK(fp.bufferFeatures == 0x7Fu);
    }

    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev) == VK_SUCCESS);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);

    VkBufferCreateInfo bci{};
    bci.size = 1024u;
    bci.usage = 0x80u;
    VkBuffer vb0 = nullptr;
    VkBuffer vb1 = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &vb0) == VK_SUCCESS);
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &vb1) == VK_SUCCESS);

    VkCommandPool pool = nullptr;
    VkCommandPoolCreateInfo cpci{};
    CHECK(fex_vkCreateCommandPool(dev, &cpci, nullptr, &pool) == VK_SUCCESS);
    VkCommandBuffer cb = nullptr;
    VkCommandBufferAllocateInfo cbai{};
    cbai.commandPool = pool;
    cbai.commandBufferCount = 1u;
    CHECK(fex_vkAllocateCommandBuffers(dev, &cbai, &cb) == VK_SUCCESS);

    VkCommandBufferBeginInfo bi{};
    CHECK(fex_vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS);
    const float blend[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    fex_vkCmdSetBlendConstants(cb, blend);
    fex_vkCmdSetDepthBias(cb, 1.0f, 0.0f, 1.5f);
    fex_vkCmdSetStencilReference(cb, 3u, 0xABu);
    VkBuffer vbs[2] = {vb0, vb1};
    VkDeviceSize offs[2] = {16u, 64u};
    fex_vkCmdBindVertexBuffers(cb, 0u, 2u, vbs, offs);
    fex_vkCmdDrawIndexed(cb, 36u, 2u, 12u, -4, 1u);
    CHECK(fex_vkEndCommandBuffer(cb) == VK_SUCCESS);

    VkSubmitInfo sub{};
    sub.commandBufferCount = 1u;
    sub.pCommandBuffers = &cb;
    CHECK(fex_vkQueueSubmit(q, 1u, &sub, nullptr) == VK_SUCCESS);

    bool saw_bias = false, saw_blend = false, saw_stencil = false, saw_draw_idx = false;
    uint32_t vb_binds = 0u;
    for (const auto& cmd : d3d8_mock.decoded) {
      if (cmd.type == FEX_GPU_VK_CMD_SET_DEPTH_BIAS) saw_bias = true;
      if (cmd.type == FEX_GPU_VK_CMD_SET_BLEND_CONSTANTS) saw_blend = true;
      if (cmd.type == FEX_GPU_VK_CMD_SET_STENCIL_REFERENCE) saw_stencil = true;
      if (cmd.type == FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS) ++vb_binds;
      if (cmd.type == FEX_GPU_VK_CMD_DRAW_INDEXED) saw_draw_idx = true;
    }
    CHECK(saw_bias && saw_blend && saw_stencil && saw_draw_idx && vb_binds == 2u);

    fex_vkFreeCommandBuffers(dev, pool, 1u, &cb);
    fex_vkDestroyCommandPool(dev, pool, nullptr);
    fex_vkDestroyBuffer(dev, vb1, nullptr);
    fex_vkDestroyBuffer(dev, vb0, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // 64B GraphicsPipeline state packing, 0x136 BeginRendering, and replay_records pruning/coalescing.
  {
    fex::vk::ResetVulkanBridgeForTesting();
    MockVkGpuState mock{};
    FexGpuHostDispatch dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &mock,
    };
    fex_gpu_set_host_dispatch(&dispatch);

    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &inst) == VK_SUCCESS);
    uint32_t pd_cnt = 1u;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &pd_cnt, &phys) == VK_SUCCESS);
    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev) == VK_SUCCESS);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);

    // 1. 64B FexGpuVkCmdCreateGraphicsPipeline packing.
    const uint32_t spv_words[4] = {0x07230203u, 0x00010000u, 0u, 1u};
    VkShaderModuleCreateInfo smci{0, nullptr, 0, sizeof(spv_words), spv_words};
    VkShaderModule vs = nullptr;
    VkShaderModule fs = nullptr;
    CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &vs) == VK_SUCCESS);
    CHECK(fex_vkCreateShaderModule(dev, &smci, nullptr, &fs) == VK_SUCCESS);

    VkDescriptorSetLayoutBinding dslb{0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, 0x10u, nullptr};
    VkDescriptorSetLayoutCreateInfo dslci{0, nullptr, 0, 1u, &dslb};
    VkDescriptorSetLayout dsl = nullptr;
    CHECK(fex_vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS);

    VkPipelineLayoutCreateInfo plci{0, nullptr, 0, 1u, &dsl, 0u, nullptr};
    VkPipelineLayout pl = nullptr;
    CHECK(fex_vkCreatePipelineLayout(dev, &plci, nullptr, &pl) == VK_SUCCESS);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].stage = 0x01u;
    stages[0].module = vs;
    stages[1].stage = 0x10u;
    stages[1].module = fs;

    VkPipelineColorBlendAttachmentState cb_att{};
    cb_att.blendEnable = 1u;
    cb_att.srcColorBlendFactor = 6u;
    cb_att.dstColorBlendFactor = 7u;
    cb_att.colorBlendOp = 0u;
    cb_att.srcAlphaBlendFactor = 1u;
    cb_att.dstAlphaBlendFactor = 0u;
    cb_att.alphaBlendOp = 2u;
    cb_att.colorWriteMask = 0xFu;

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.attachmentCount = 1u;
    cb.pAttachments = &cb_att;

    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.depthTestEnable = 1u;
    ds.depthWriteEnable = 1u;
    ds.depthCompareOp = 4u;
    ds.stencilTestEnable = 1u;
    ds.front = {1u, 2u, 3u, 7u, 0xAAu, 0x55u, 0u};
    ds.back = {4u, 5u, 6u, 2u, 0xFFu, 0xFFu, 0u};

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; // 4

    struct LocalMultisampleState {
      uint32_t sType;
      const void* pNext;
      VkFlags flags;
      uint32_t rasterizationSamples;
      VkBool32 sampleShadingEnable;
      float minSampleShading;
      const uint32_t* pSampleMask;
      VkBool32 alphaToCoverageEnable;
      VkBool32 alphaToOneEnable;
    } ms{};
    ms.rasterizationSamples = 4u;
    ms.alphaToCoverageEnable = 1u;

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.stageCount = 2u;
    gpci.pStages = stages;
    gpci.pInputAssemblyState = &ia;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.layout = pl;

    VkPipeline pipe = nullptr;
    CHECK(fex_vkCreateGraphicsPipelines(dev, nullptr, 1u, &gpci, nullptr, &pipe) == VK_SUCCESS);

    VkCommandPool pool = nullptr;
    VkCommandPoolCreateInfo cpci{};
    CHECK(fex_vkCreateCommandPool(dev, &cpci, nullptr, &pool) == VK_SUCCESS);
    VkCommandBuffer cmd = nullptr;
    VkCommandBufferAllocateInfo cbai{0, nullptr, pool, 0u, 1u};
    CHECK(fex_vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS);

    // 2. 0x136 FEX_GPU_VK_CMD_BEGIN_RENDERING with depth loadOp & depth_clear.
    VkImageCreateInfo ici{0, nullptr, 0, 1u, 37u, {64u, 64u, 1u}, 1u, 1u, 1u, 0u, 0x14u, 0u};
    const size_t decoded_before_image_create = mock.decoded.size();
    VkImage color_img = nullptr;
    VkImage depth_img = nullptr;
    CHECK(fex_vkCreateImage(dev, &ici, nullptr, &color_img) == VK_SUCCESS);
    ici.format = 126u;
    ici.usage = 0x20u;
    CHECK(fex_vkCreateImage(dev, &ici, nullptr, &depth_img) == VK_SUCCESS);

    VkImageViewCreateInfo ivci{0, nullptr, 0, color_img, 1u, 37u, {}, {1u, 0u, 1u, 0u, 1u}};
    VkImageView color_view = nullptr;
    VkImageView color_view2 = nullptr;
    VkImageView depth_view = nullptr;
    CHECK(fex_vkCreateImageView(dev, &ivci, nullptr, &color_view) == VK_SUCCESS);
    CHECK(fex_vkCreateImageView(dev, &ivci, nullptr, &color_view2) == VK_SUCCESS);
    ivci.image = depth_img;
    ivci.format = 126u;
    ivci.subresourceRange.aspectMask = 2u;
    CHECK(fex_vkCreateImageView(dev, &ivci, nullptr, &depth_view) == VK_SUCCESS);

    VkCommandBufferBeginInfo cbbi{};
    CHECK(fex_vkBeginCommandBuffer(cmd, &cbbi) == VK_SUCCESS);
    VkRenderingAttachmentInfo color_att{};
    color_att.imageView = color_view;
    color_att.loadOp = 0u;  // LOAD
    color_att.storeOp = 1u; // DONT_CARE
    color_att.clearValue.color.float32[0] = 0.5f;
    VkRenderingAttachmentInfo depth_att{};
    depth_att.imageView = depth_view;
    depth_att.loadOp = 0u;  // LOAD
    depth_att.storeOp = 1u; // DONT_CARE
    depth_att.clearValue.depthStencil.depth = 0.25f;
    VkRenderingInfo ri{0, nullptr, 0u, {{0, 0}, {64u, 64u}}, 1u, 0u, 1u, &color_att, &depth_att, nullptr};
    fex_vkCmdBeginRendering(cmd, &ri);
    fex_vkCmdEndRendering(cmd);

    VkRenderingInfo ri_nodepth{0, nullptr, 0u, {{0, 0}, {32u, 32u}}, 1u, 0u, 1u, &color_att, nullptr, nullptr};
    fex_vkCmdBeginRendering(cmd, &ri_nodepth);
    fex_vkCmdEndRendering(cmd);

    CHECK(fex_vkEndCommandBuffer(cmd) == VK_SUCCESS);
    VkSubmitInfo sub{0, nullptr, 0, nullptr, nullptr, 1u, &cmd, 0, nullptr};
    CHECK(fex_vkQueueSubmit(q, 1u, &sub, nullptr) == VK_SUCCESS);

    bool saw_pipe64 = false;
    uint32_t begin_rendering_count = 0u;
    bool saw_br_depth = false;
    bool saw_br_nodepth = false;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE) {
        CHECK(c.size_bytes == sizeof(FexGpuVkCmdCreateGraphicsPipeline));
        CHECK(sizeof(FexGpuVkCmdCreateGraphicsPipeline) == 64u);
        FexGpuVkCmdCreateGraphicsPipeline pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        const uint32_t expected_blend =
            6u | (7u << 5u) | (0u << 10u) | (1u << 13u) | (0u << 18u) | (2u << 23u) |
            (0xFu << 26u) | (1u << 30u) | (1u << 31u);
        const uint32_t expected_ds =
            1u | (4u << 1u) | (1u << 4u) | (1u << 5u) | (0xAAu << 8u) | (0x55u << 16u);
        const uint32_t expected_sf = 1u | (2u << 4u) | (3u << 8u) | (7u << 12u);
        const uint32_t expected_sb = 4u | (5u << 4u) | (6u << 8u) | (2u << 12u);
        const uint32_t expected_rms =
            (static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) & 0xFFu) |
            (4u << 8u) | (1u << 16u) | (1u << 17u);
        CHECK(pkt.blend_state == expected_blend);
        CHECK(pkt.depth_stencil_state == expected_ds);
        CHECK(pkt.stencil_front == expected_sf);
        CHECK(pkt.stencil_back == expected_sb);
        CHECK(pkt.raster_ms_state == expected_rms);
        CHECK(pkt.reserved == 0u);
        CHECK((c.flags & 1u) != 0u);
        CHECK(((c.flags >> 1u) & 3u) == 1u);
        saw_pipe64 = true;
      } else if (c.type == FEX_GPU_VK_CMD_BEGIN_RENDERING) {
        CHECK(c.size_bytes == sizeof(FexGpuVkCmdBeginRendering));
        CHECK(sizeof(FexGpuVkCmdBeginRendering) == 64u);
        FexGpuVkCmdBeginRendering pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (begin_rendering_count == 0u) {
          CHECK(c.flags == (1u | 2u | 4u | 8u | 16u));
          CHECK(pkt.depth_image_id != 0u);
          CHECK(pkt.depth_clear == 0.25f);
          CHECK(pkt.color_count == 1u);
          saw_br_depth = true;
        } else if (begin_rendering_count == 1u) {
          CHECK((c.flags & 2u) == 0u);
          CHECK(pkt.depth_image_id == 0u);
          CHECK(pkt.depth_clear == 1.0f);
          saw_br_nodepth = true;
        }
        ++begin_rendering_count;
      }
    }
    CHECK(saw_pipe64);
    CHECK(begin_rendering_count == 2u);
    CHECK(saw_br_depth);
    CHECK(saw_br_nodepth);

    uint32_t color_image_id = 0u;
    uint32_t depth_image_id = 0u;
    uint32_t image_device_id = 0u;
    uint32_t color_view_id = 0u;
    uint32_t color_view2_id = 0u;
    uint32_t depth_view_id = 0u;
    for (size_t i = decoded_before_image_create; i < mock.decoded.size(); ++i) {
      const auto& c = mock.decoded[i];
      if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE) {
        FexGpuVkCmdCreateImage pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (pkt.format == 37u && pkt.usage == 0x14u) {
          color_image_id = pkt.image_id;
          image_device_id = pkt.device_id;
        }
        if (pkt.format == 126u && pkt.usage == 0x20u) {
          depth_image_id = pkt.image_id;
          image_device_id = pkt.device_id;
        }
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW) {
        FexGpuVkCmdCreateImageView pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (pkt.image_id == color_image_id) {
          if (color_view_id == 0u) color_view_id = pkt.view_id;
          else color_view2_id = pkt.view_id;
        } else if (pkt.image_id == depth_image_id) {
          depth_view_id = pkt.view_id;
        }
      }
    }
    CHECK(color_image_id != 0u && depth_image_id != 0u);
    CHECK(color_view_id != 0u && color_view2_id != 0u && depth_view_id != 0u);

    // 3. replay_records pruning on destroy and coalescing on CREATE_BIND_GROUP.
    VkBufferCreateInfo bci{0, nullptr, 0, 256u, 0x10u, 0, 0, nullptr};
    VkBuffer buf_dead = nullptr;
    VkBuffer buf_live1 = nullptr;
    VkBuffer buf_live2 = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf_dead) == VK_SUCCESS);
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf_live1) == VK_SUCCESS);
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf_live2) == VK_SUCCESS);

    VkSamplerCreateInfo sci{};
    VkSampler smp_dead = nullptr;
    CHECK(fex_vkCreateSampler(dev, &sci, nullptr, &smp_dead) == VK_SUCCESS);

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4u};
    VkDescriptorPoolCreateInfo dpci{0, nullptr, 0u, 2u, 1u, &dps};
    VkDescriptorPool dpool = nullptr;
    CHECK(fex_vkCreateDescriptorPool(dev, &dpci, nullptr, &dpool) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo dsai{0, nullptr, dpool, 1u, &dsl};
    VkDescriptorSet dset = nullptr;
    CHECK(fex_vkAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS);

    VkDescriptorBufferInfo dbi1{buf_live1, 0u, 128u};
    VkWriteDescriptorSet wds1{0, nullptr, dset, 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                              nullptr, &dbi1, nullptr};
    fex_vkUpdateDescriptorSets(dev, 1u, &wds1, 0u, nullptr);

    VkDescriptorBufferInfo dbi2{buf_live2, 64u, 192u};
    VkWriteDescriptorSet wds2{0, nullptr, dset, 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                              nullptr, &dbi2, nullptr};
    fex_vkUpdateDescriptorSets(dev, 1u, &wds2, 0u, nullptr);

    VkDescriptorBufferInfo dbi_dead{buf_dead, 0u, 64u};
    VkWriteDescriptorSet wds_dead{0, nullptr, dset, 1u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                  nullptr, &dbi_dead, nullptr};
    fex_vkUpdateDescriptorSets(dev, 1u, &wds_dead, 0u, nullptr);

    VkDescriptorImageInfo live_image_info{nullptr, color_view2, 0u};
    VkWriteDescriptorSet wds_live_image{0, nullptr, dset, 2u, 0u, 1u,
                                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                        &live_image_info, nullptr, nullptr};
    fex_vkUpdateDescriptorSets(dev, 1u, &wds_live_image, 0u, nullptr);
    VkDescriptorImageInfo dead_image_info{nullptr, depth_view, 0u};
    VkWriteDescriptorSet wds_dead_image{0, nullptr, dset, 3u, 0u, 1u,
                                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                        &dead_image_info, nullptr, nullptr};
    fex_vkUpdateDescriptorSets(dev, 1u, &wds_dead_image, 0u, nullptr);

    // Flush pending commands before pruning so we only observe replay after -9.
    const size_t decoded_before_buffer_flush = mock.decoded.size();
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    uint32_t dead_buffer_id = 0u;
    uint32_t dead_buffer_device_id = 0u;
    for (size_t i = decoded_before_buffer_flush; i < mock.decoded.size(); ++i) {
      const auto& c = mock.decoded[i];
      if (c.type == FEX_GPU_VK_CMD_CREATE_BUFFER) {
        dead_buffer_id = c.w0;
        dead_buffer_device_id = c.w1;
        break;
      }
    }
    CHECK(dead_buffer_id != 0u && dead_buffer_device_id != 0u);

    // Destroy resources; their create records should be pruned from replay_records.
    fex_vkDestroyBuffer(dev, buf_dead, nullptr);
    fex_vkDestroyImageView(dev, color_view, nullptr);
    fex_vkDestroyImageView(dev, depth_view, nullptr);
    fex_vkDestroyImage(dev, depth_img, nullptr);
    fex_vkDestroySampler(dev, smp_dead, nullptr);
    fex_vkDestroyShaderModule(dev, fs, nullptr);
    fex_vkDestroyPipeline(dev, pipe, nullptr);

    mock.decoded.clear();
    mock.fail_next_submit_ebadf = 1;
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);

    uint32_t replayed_bg_count = 0u;
    uint32_t replayed_sampler_count = 0u;
    uint32_t replayed_gfx_pipe_count = 0u;
    uint32_t replayed_shader_count = 0u;
    uint32_t replayed_img_count = 0u;
    uint32_t replayed_view_count = 0u;
    uint32_t replayed_buf_count = 0u;
    bool saw_dead_buffer_destroy = false;
    bool replayed_dead_buffer = false;
    bool saw_destroy_color_view = false;
    bool saw_destroy_depth_view = false;
    bool saw_destroy_depth_image = false;
    bool replayed_dead_image = false;
    bool replayed_color_view2 = false;
    bool replayed_dead_view = false;
    size_t destroy_color_view_index = SIZE_MAX;
    size_t destroy_depth_view_index = SIZE_MAX;
    size_t destroy_depth_image_index = SIZE_MAX;
    for (size_t command_index = 0; command_index < mock.decoded.size(); ++command_index) {
      const auto& c = mock.decoded[command_index];
      if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP) {
        ++replayed_bg_count;
        FexGpuVkCmdCreateBindGroup bg{};
        std::memcpy(&bg, c.raw.data(), sizeof(bg));
        if (bg.binding == 0u) {
          CHECK(bg.offset == 64u);
          CHECK(bg.range == 192u);
        } else if (bg.binding == 2u) {
          CHECK((bg.hdr.flags & FEX_GPU_VK_BIND_GROUP_FLAG_COMBINED_IMAGE_SAMPLER) != 0u);
          CHECK(bg.buffer_id == color_view2_id);
        } else {
          CHECK(false);
        }
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_SAMPLER) {
        ++replayed_sampler_count;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE) {
        ++replayed_gfx_pipe_count;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_SHADER_MODULE) {
        ++replayed_shader_count;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE ||
                 c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_EXT) {
        ++replayed_img_count;
        uint32_t image_id = c.w0;
        if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_EXT) {
          FexGpuVkCmdCreateImageExt pkt{};
          std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
          image_id = pkt.image_id;
        }
        if (image_id == depth_image_id) replayed_dead_image = true;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW ||
                 c.type == FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT) {
        ++replayed_view_count;
        FexGpuVkCmdCreateImageView pkt{};
        std::memcpy(&pkt, c.raw.data(), sizeof(pkt));
        if (pkt.view_id == color_view2_id) replayed_color_view2 = true;
        if (pkt.view_id == color_view_id || pkt.view_id == depth_view_id) replayed_dead_view = true;
      } else if (c.type == FEX_GPU_VK_CMD_CREATE_BUFFER) {
        ++replayed_buf_count;
        if (c.w0 == dead_buffer_id) replayed_dead_buffer = true;
      } else if (c.type == FEX_GPU_VK_CMD_DESTROY_BUFFER) {
        CHECK(c.size_bytes == sizeof(FexGpuVkCmdDestroyBuffer));
        FexGpuVkCmdDestroyBuffer destroy{};
        std::memcpy(&destroy, c.raw.data(), sizeof(destroy));
        if (destroy.buffer_id == dead_buffer_id) {
          CHECK(destroy.device_id == dead_buffer_device_id);
          saw_dead_buffer_destroy = true;
        }
      } else if (c.type == FEX_GPU_VK_CMD_DESTROY_IMAGE_VIEW) {
        CHECK(c.size_bytes == sizeof(FexGpuVkCmdDestroyImageView));
        FexGpuVkCmdDestroyImageView destroy{};
        std::memcpy(&destroy, c.raw.data(), sizeof(destroy));
        CHECK(destroy.device_id == image_device_id);
        if (destroy.view_id == color_view_id) {
          saw_destroy_color_view = true;
          destroy_color_view_index = command_index;
        } else if (destroy.view_id == depth_view_id) {
          saw_destroy_depth_view = true;
          destroy_depth_view_index = command_index;
        }
      } else if (c.type == FEX_GPU_VK_CMD_DESTROY_IMAGE) {
        CHECK(c.size_bytes == sizeof(FexGpuVkCmdDestroyImage));
        FexGpuVkCmdDestroyImage destroy{};
        std::memcpy(&destroy, c.raw.data(), sizeof(destroy));
        CHECK(destroy.device_id == image_device_id);
        if (destroy.image_id == depth_image_id) {
          saw_destroy_depth_image = true;
          destroy_depth_image_index = command_index;
        }
      }
    }
    CHECK(replayed_bg_count == 2u); // buffer binding 0 and the still-live color image view binding 2
    CHECK(replayed_sampler_count == 0u);
    CHECK(replayed_gfx_pipe_count == 0u);
    CHECK(replayed_shader_count == 1u); // only vs remains
    CHECK(replayed_img_count == 1u);    // only color_img remains
    CHECK(replayed_view_count == 1u);   // only color_view2 remains
    CHECK(replayed_buf_count == 2u);    // only buf_live1 and buf_live2 remain
    CHECK(saw_dead_buffer_destroy);
    CHECK(!replayed_dead_buffer);
    CHECK(saw_destroy_color_view && saw_destroy_depth_view && saw_destroy_depth_image);
    CHECK(destroy_color_view_index < destroy_depth_view_index);
    CHECK(destroy_depth_view_index < destroy_depth_image_index);
    CHECK(!replayed_dead_image && !replayed_dead_view && replayed_color_view2);

    fex_vkDestroyBuffer(dev, buf_live2, nullptr);
    fex_vkDestroyBuffer(dev, buf_live1, nullptr);
    fex_vkDestroyImageView(dev, color_view2, nullptr);
    fex_vkDestroyImage(dev, color_img, nullptr);
    fex_vkDestroyShaderModule(dev, vs, nullptr);
    fex_vkDestroyDescriptorPool(dev, dpool, nullptr);
    fex_vkDestroyPipelineLayout(dev, pl, nullptr);
    fex_vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    fex_vkFreeCommandBuffers(dev, pool, 1u, &cmd);
    fex_vkDestroyCommandPool(dev, pool, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // Native host dirty-page sync contract: fex_vkMapMemory host_ptr is updated in-place by
  // fex_vkUploadMappedRange across 64 KiB chunks / 4 KiB pages, and clean pages are skipped.
  {
    MockVkGpuState mock{};
    FexGpuHostDispatch dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &mock,
    };
    fex_gpu_set_host_dispatch(&dispatch);

    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &inst) == VK_SUCCESS);
    uint32_t pd_cnt = 1;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &pd_cnt, &phys) == VK_SUCCESS);
    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, nullptr, nullptr, &dev) == VK_SUCCESS);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);

    constexpr VkDeviceSize kMapOffset = 4096u;
    constexpr VkDeviceSize kMapSize = 70000u; // spans > 64 KiB chunk + partial tail page
    constexpr VkDeviceSize kTotalSize = kMapOffset + kMapSize;

    VkBufferCreateInfo bci{};
    bci.sType = 12;
    bci.size = kTotalSize;
    bci.usage = 0x1u;
    VkBuffer buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf) == VK_SUCCESS);

    VkMemoryAllocateInfo mai{};
    mai.sType = 5;
    mai.allocationSize = kTotalSize;
    mai.memoryTypeIndex = 0u;
    VkDeviceMemory mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf, mem, 0u) == VK_SUCCESS);

    void* host_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev, mem, kMapOffset, kMapSize, 0u, &host_ptr) == VK_SUCCESS);
    CHECK(host_ptr != nullptr);
    const auto* host_bytes = static_cast<const uint8_t*>(host_ptr);

    std::vector<uint8_t> guest_buf(kMapSize, 0u);
    // Clean diff: no bytes differ from host_ptr.
    CHECK(std::memcmp(guest_buf.data(), host_bytes, kMapSize) == 0);

    // Dirty two contiguous pages [0, 8192) in chunk 0 and the trailing partial page in chunk 1.
    guest_buf[123u] = 0x11u;
    guest_buf[4096u + 55u] = 0x22u;
    guest_buf[65536u + 100u] = 0x33u;

    mock.decoded.clear();
    CHECK(fex_vkUploadMappedRange(dev, mem, kMapOffset, 8192u, guest_buf.data()) == VK_SUCCESS);
    CHECK(fex_vkUploadMappedRange(dev, mem, kMapOffset + 65536u, kMapSize - 65536u,
                                  guest_buf.data() + 65536u) == VK_SUCCESS);
    CHECK(host_bytes[123u] == 0x11u);
    CHECK(host_bytes[4096u + 55u] == 0x22u);
    CHECK(host_bytes[65536u + 100u] == 0x33u);
    CHECK(std::memcmp(guest_buf.data(), host_bytes, kMapSize) == 0);

    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    uint32_t upload_pkts = 0;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
        ++upload_pkts;
      }
    }
    CHECK(upload_pkts == 2u);

    fex_vkUnmapMemory(dev, mem);
    fex_vkFreeMemory(dev, mem, nullptr);
    fex_vkDestroyBuffer(dev, buf, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // Test: vkResetDescriptorPool prunes bind_group_replay & vkUpdateDescriptorSetWithTemplate batches
  {
    MockVkGpuState mock{};
    FexGpuHostDispatch dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &mock,
    };
    fex_gpu_set_host_dispatch(&dispatch);
    VkApplicationInfo app{};
    app.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 0);
    VkInstanceCreateInfo ici{};
    ici.pApplicationInfo = &app;
    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS);
    uint32_t phys_count = 1u;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &phys_count, &phys) == VK_SUCCESS);
    VkDeviceCreateInfo dci{};
    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);

    VkBufferCreateInfo bci{};
    bci.size = 256u;
    bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    VkBuffer ubo = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &ubo) == VK_SUCCESS);

    VkDescriptorSetLayoutBinding dsl_binding{};
    dsl_binding.binding = 0u;
    dsl_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    dsl_binding.descriptorCount = 1u;
    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.bindingCount = 1u;
    dslci.pBindings = &dsl_binding;
    VkDescriptorSetLayout dsl = nullptr;
    CHECK(fex_vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS);

    VkDescriptorPoolSize pool_sz{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4u};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.maxSets = 4u;
    dpci.poolSizeCount = 1u;
    dpci.pPoolSizes = &pool_sz;
    VkDescriptorPool pool = nullptr;
    CHECK(fex_vkCreateDescriptorPool(dev, &dpci, nullptr, &pool) == VK_SUCCESS);

    VkDescriptorSetAllocateInfo dsai{};
    dsai.descriptorPool = pool;
    dsai.descriptorSetCount = 1u;
    dsai.pSetLayouts = &dsl;
    VkDescriptorSet ds = nullptr;
    CHECK(fex_vkAllocateDescriptorSets(dev, &dsai, &ds) == VK_SUCCESS && ds != nullptr);

    VkDescriptorBufferInfo dbi{ubo, 0u, 256u};
    VkWriteDescriptorSet wds{};
    wds.dstSet = ds;
    wds.dstBinding = 0u;
    wds.descriptorCount = 1u;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    wds.pBufferInfo = &dbi;
    fex_vkUpdateDescriptorSets(dev, 1u, &wds, 0u, nullptr);
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);

    // Resetting the pool must prune the descriptor set from bind_group_replay.
    CHECK(fex_vkResetDescriptorPool(dev, pool, 0u) == VK_SUCCESS);
    mock.decoded.clear();
    mock.fail_next_submit_ebadf = 1;
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    uint32_t replayed_bg = 0u;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP) {
        ++replayed_bg;
      }
    }
    CHECK(replayed_bg == 0u);

    fex_vkDestroyDescriptorPool(dev, pool, nullptr);
    fex_vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    fex_vkDestroyBuffer(dev, ubo, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // Test: vkCmdUpdateBuffer does not trigger buffer_readback and updates mapped memory directly
  {
    MockVkGpuState mock{};
    FexGpuHostDispatch dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &mock,
    };
    fex_gpu_set_host_dispatch(&dispatch);
    VkApplicationInfo app{};
    app.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 0);
    VkInstanceCreateInfo ici{};
    ici.pApplicationInfo = &app;
    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS);
    uint32_t phys_count = 1u;
    VkPhysicalDevice phys = nullptr;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &phys_count, &phys) == VK_SUCCESS);
    VkDeviceCreateInfo dci{};
    VkDevice dev = nullptr;
    CHECK(fex_vkCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);

    VkMemoryAllocateInfo mai{};
    mai.allocationSize = 4096u;
    VkDeviceMemory mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS);
    CHECK(!fex_vkMemoryHasBindings(dev, mem));

    VkBufferCreateInfo bci{};
    bci.size = 256u;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &bci, nullptr, &buf) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, buf, mem, 0u) == VK_SUCCESS);
    CHECK(fex_vkMemoryHasBindings(dev, mem));

    void* mapped = nullptr;
    CHECK(fex_vkMapMemory(dev, mem, 0u, 4096u, 0u, &mapped) == VK_SUCCESS);
    std::memset(mapped, 0, 4096u);

    VkCommandPoolCreateInfo cpci{};
    VkCommandPool cp = nullptr;
    CHECK(fex_vkCreateCommandPool(dev, &cpci, nullptr, &cp) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cbai{};
    cbai.commandPool = cp;
    cbai.commandBufferCount = 1u;
    VkCommandBuffer cb = nullptr;
    CHECK(fex_vkAllocateCommandBuffers(dev, &cbai, &cb) == VK_SUCCESS);
    VkCommandBufferBeginInfo cbbi{};
    CHECK(fex_vkBeginCommandBuffer(cb, &cbbi) == VK_SUCCESS);
    const uint32_t upd_val = 0x12345678u;
    fex_vkCmdUpdateBuffer(cb, buf, 16u, sizeof(upd_val), &upd_val);
    CHECK(fex_vkEndCommandBuffer(cb) == VK_SUCCESS);

    VkFenceCreateInfo fci{};
    VkFence fence = nullptr;
    CHECK(fex_vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS);
    g_readback_mock = ReadbackMockState{};
    VkSubmitInfo si{};
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cb;
    CHECK(fex_vkQueueSubmit(q, 1u, &si, fence) == VK_SUCCESS);
    CHECK(fex_vkWaitForFences(dev, 1u, &fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(fex_vkQueueWaitIdle(q) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 0u);
    uint32_t read_back = 0u;
    std::memcpy(&read_back, static_cast<const uint8_t*>(mapped) + 16u, sizeof(read_back));
    CHECK(read_back == upd_val);

    // Test fex_vkUploadMappedRangeAlreadyDiffed uploads directly without re-diffing.
    mock.decoded.clear();
    static_cast<uint8_t*>(mapped)[0] = 0x7Fu;
    CHECK(fex_vkUploadMappedRangeAlreadyDiffed(dev, mem, 0u, 64u) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(q, 0u, nullptr, nullptr) == VK_SUCCESS);
    uint32_t already_diffed_uploads = 0u;
    for (const auto& c : mock.decoded) {
      if (c.type == FEX_GPU_VK_CMD_UPLOAD_STAGING) {
        ++already_diffed_uploads;
      }
    }
    CHECK(already_diffed_uploads == 1u);

    fex_vkDestroyFence(dev, fence, nullptr);
    fex_vkDestroyCommandPool(dev, cp, nullptr);
    fex_vkUnmapMemory(dev, mem);
    fex_vkDestroyBuffer(dev, buf, nullptr);
    fex_vkFreeMemory(dev, mem, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  // Wave 390: vkCmdCopyBuffer only marks gpu_written on host-mapped readback buffers (not vertex/index/uniform or unmapped).
  {
    MockVkGpuState mock{};
    FexGpuHostDispatch dispatch{
        .context_create = &MockCreate,
        .context_destroy = &MockDestroy,
        .submit = &MockSubmit,
        .userdata = &mock,
    };
    fex_gpu_set_host_dispatch(&dispatch);
    g_readback_mock = ReadbackMockState{};
    g_readback_mock.fill_byte = 0x5Au;
    g_readback_mock.return_byte_count = true;

    VkInstance inst = nullptr;
    CHECK(fex_vkCreateInstance(nullptr, nullptr, &inst) == VK_SUCCESS && inst != nullptr);
    VkPhysicalDevice phys_rb = nullptr;
    uint32_t phys_cnt = 1u;
    CHECK(fex_vkEnumeratePhysicalDevices(inst, &phys_cnt, &phys_rb) == VK_SUCCESS && phys_rb != nullptr);
    VkDevice dev = nullptr;
    VkDeviceCreateInfo dci_rb{};
    CHECK(fex_vkCreateDevice(phys_rb, &dci_rb, nullptr, &dev) == VK_SUCCESS && dev != nullptr);
    VkQueue q = nullptr;
    fex_vkGetDeviceQueue(dev, 0u, 0u, &q);
    CHECK(q != nullptr);

    VkBufferCreateInfo src_bci{};
    src_bci.size = 256u;
    src_bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer src_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &src_bci, nullptr, &src_buf) == VK_SUCCESS);

    // Vertex buffer (even if bound to mapped memory) must NOT be marked gpu_written by vkCmdCopyBuffer.
    VkBufferCreateInfo vb_bci{};
    vb_bci.size = 256u;
    vb_bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VkBuffer vb_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &vb_bci, nullptr, &vb_buf) == VK_SUCCESS);
    VkMemoryAllocateInfo vb_mai{};
    vb_mai.allocationSize = 256u;
    VkDeviceMemory vb_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &vb_mai, nullptr, &vb_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, vb_buf, vb_mem, 0u) == VK_SUCCESS);
    void* vb_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev, vb_mem, 0u, 256u, 0u, &vb_ptr) == VK_SUCCESS);

    // Unmapped transfer-dst buffer must NOT trigger readback either.
    VkBufferCreateInfo dev_bci{};
    dev_bci.size = 256u;
    dev_bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer dev_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &dev_bci, nullptr, &dev_buf) == VK_SUCCESS);
    VkDeviceMemory dev_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &vb_mai, nullptr, &dev_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, dev_buf, dev_mem, 0u) == VK_SUCCESS);

    // Host-mapped readback buffer (TRANSFER_DST, mapped) MUST trigger readback.
    VkBufferCreateInfo rb_bci{};
    rb_bci.size = 256u;
    rb_bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer rb_buf = nullptr;
    CHECK(fex_vkCreateBuffer(dev, &rb_bci, nullptr, &rb_buf) == VK_SUCCESS);
    VkDeviceMemory rb_mem = nullptr;
    CHECK(fex_vkAllocateMemory(dev, &vb_mai, nullptr, &rb_mem) == VK_SUCCESS);
    CHECK(fex_vkBindBufferMemory(dev, rb_buf, rb_mem, 0u) == VK_SUCCESS);
    void* rb_ptr = nullptr;
    CHECK(fex_vkMapMemory(dev, rb_mem, 0u, 256u, 0u, &rb_ptr) == VK_SUCCESS);

    VkCommandPool cp = nullptr;
    VkCommandPoolCreateInfo cpci{};
    CHECK(fex_vkCreateCommandPool(dev, &cpci, nullptr, &cp) == VK_SUCCESS);
    VkCommandBuffer cb = nullptr;
    VkCommandBufferAllocateInfo cbai{};
    cbai.commandPool = cp;
    cbai.commandBufferCount = 1u;
    CHECK(fex_vkAllocateCommandBuffers(dev, &cbai, &cb) == VK_SUCCESS);
    VkFenceCreateInfo fci_rb{};
    fci_rb.flags = 1u;
    VkFence fence = nullptr;
    CHECK(fex_vkCreateFence(dev, &fci_rb, nullptr, &fence) == VK_SUCCESS);

    VkCommandBufferBeginInfo cbbi{};
    CHECK(fex_vkBeginCommandBuffer(cb, &cbbi) == VK_SUCCESS);
    VkBufferCopy bc{};
    bc.size = 64u;
    fex_vkCmdCopyBuffer(cb, src_buf, vb_buf, 1u, &bc);
    fex_vkCmdCopyBuffer(cb, src_buf, dev_buf, 1u, &bc);
    CHECK(fex_vkEndCommandBuffer(cb) == VK_SUCCESS);

    VkSubmitInfo si{};
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cb;
    CHECK(fex_vkQueueSubmit(q, 1u, &si, fence) == VK_SUCCESS);
    CHECK(fex_vkWaitForFences(dev, 1u, &fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 0u);

    CHECK(fex_vkBeginCommandBuffer(cb, &cbbi) == VK_SUCCESS);
    fex_vkCmdCopyBuffer(cb, src_buf, rb_buf, 1u, &bc);
    CHECK(fex_vkEndCommandBuffer(cb) == VK_SUCCESS);
    CHECK(fex_vkQueueSubmit(q, 1u, &si, fence) == VK_SUCCESS);
    CHECK(fex_vkWaitForFences(dev, 1u, &fence, VK_TRUE, 0ull) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);
    CHECK(g_readback_mock.last_size == 64u);
    CHECK(static_cast<const uint8_t*>(rb_ptr)[0] == 0x5Au);
    CHECK(fex_vkQueueWaitIdle(q) == VK_SUCCESS);
    CHECK(g_readback_mock.calls == 1u);

    fex_vkDestroyFence(dev, fence, nullptr);
    fex_vkDestroyCommandPool(dev, cp, nullptr);
    fex_vkUnmapMemory(dev, rb_mem);
    fex_vkDestroyBuffer(dev, rb_buf, nullptr);
    fex_vkFreeMemory(dev, rb_mem, nullptr);
    fex_vkDestroyBuffer(dev, dev_buf, nullptr);
    fex_vkFreeMemory(dev, dev_mem, nullptr);
    fex_vkUnmapMemory(dev, vb_mem);
    fex_vkDestroyBuffer(dev, vb_buf, nullptr);
    fex_vkFreeMemory(dev, vb_mem, nullptr);
    fex_vkDestroyBuffer(dev, src_buf, nullptr);
    fex_vkDestroyDevice(dev, nullptr);
    fex_vkDestroyInstance(inst, nullptr);
  }

  return 0;
}
