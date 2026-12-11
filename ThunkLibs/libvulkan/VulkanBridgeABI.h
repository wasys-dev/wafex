// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/GpuBridgeABI.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum FexGpuVulkanOpcode {
  FEX_GPU_VK_CMD_CREATE_INSTANCE = 0x100,
  FEX_GPU_VK_CMD_CREATE_DEVICE = 0x101,
  FEX_GPU_VK_CMD_CREATE_SWAPCHAIN = 0x102,
  FEX_GPU_VK_CMD_CREATE_SHADER_MODULE = 0x103,
  FEX_GPU_VK_CMD_CREATE_BUFFER = 0x104,
  FEX_GPU_VK_CMD_UPLOAD_STAGING = 0x105,
  FEX_GPU_VK_CMD_CREATE_IMAGE = 0x106,
  FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW = 0x107,
  FEX_GPU_VK_CMD_CREATE_DESCRIPTOR_SET_LAYOUT = 0x108,
  FEX_GPU_VK_CMD_CREATE_PIPELINE_LAYOUT = 0x109,
  FEX_GPU_VK_CMD_CREATE_BIND_GROUP = 0x10A,
  FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE = 0x10B,
  FEX_GPU_VK_CMD_CREATE_COMPUTE_PIPELINE = 0x10C,
  FEX_GPU_VK_CMD_BEGIN_RENDER_PASS = 0x10D,
  FEX_GPU_VK_CMD_BIND_PIPELINE = 0x10E,
  FEX_GPU_VK_CMD_BIND_BIND_GROUP = 0x10F,
  FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS = 0x110,
  FEX_GPU_VK_CMD_DRAW = 0x111,
  FEX_GPU_VK_CMD_DISPATCH = 0x112,
  FEX_GPU_VK_CMD_END_RENDER_PASS = 0x113,
  FEX_GPU_VK_CMD_QUEUE_SUBMIT = 0x114,
  FEX_GPU_VK_CMD_QUEUE_PRESENT = 0x115,
  FEX_GPU_VK_CMD_DESTROY_INSTANCE = 0x116,
  FEX_GPU_VK_CMD_DESTROY_DEVICE = 0x117,
  FEX_GPU_VK_CMD_DESTROY_SHADER_MODULE = 0x118,
  FEX_GPU_VK_CMD_BIND_INDEX_BUFFER = 0x119,
  FEX_GPU_VK_CMD_DRAW_INDEXED = 0x11A,
  FEX_GPU_VK_CMD_CREATE_SAMPLER = 0x11B,
  FEX_GPU_VK_CMD_COPY_BUFFER_TO_IMAGE = 0x11C,
  FEX_GPU_VK_CMD_SET_VIEWPORT = 0x11D,
  FEX_GPU_VK_CMD_SET_SCISSOR = 0x11E,
  FEX_GPU_VK_CMD_UPLOAD_IMAGE_STAGING = 0x11F,
  FEX_GPU_VK_CMD_PUSH_CONSTANTS = 0x120,
  FEX_GPU_VK_CMD_COPY_BUFFER = 0x121,
  FEX_GPU_VK_CMD_COPY_IMAGE = 0x122,
  FEX_GPU_VK_CMD_SET_VERTEX_LAYOUT = 0x123,
  FEX_GPU_VK_CMD_BLIT_IMAGE = 0x124,
  FEX_GPU_VK_CMD_BEGIN_RENDER_PASS_MRT = 0x125,
  FEX_GPU_VK_CMD_DRAW_INDIRECT = 0x126,
  FEX_GPU_VK_CMD_DRAW_INDEXED_INDIRECT = 0x127,
  FEX_GPU_VK_CMD_DISPATCH_INDIRECT = 0x128,
  FEX_GPU_VK_CMD_SET_BLEND_CONSTANTS = 0x129,
  FEX_GPU_VK_CMD_SET_STENCIL_REFERENCE = 0x12A,
  FEX_GPU_VK_CMD_CREATE_IMAGE_EXT = 0x12B,
  FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT = 0x12C,
  FEX_GPU_VK_CMD_SET_EXTENDED_DYNAMIC_STATE = 0x12D,
  FEX_GPU_VK_CMD_COPY_IMAGE_TO_BUFFER = 0x12E,
  FEX_GPU_VK_CMD_CLEAR_COLOR_IMAGE = 0x12F,
  FEX_GPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE = 0x130,
  FEX_GPU_VK_CMD_CLEAR_ATTACHMENTS = 0x131,
  FEX_GPU_VK_CMD_RESOLVE_IMAGE = 0x132,
  FEX_GPU_VK_CMD_SET_DEPTH_BIAS = 0x133,
  FEX_GPU_VK_CMD_QUERY_OP = 0x134,
  FEX_GPU_VK_CMD_SET_SPEC_CONSTANTS = 0x135,
  FEX_GPU_VK_CMD_BEGIN_RENDERING = 0x136,
  FEX_GPU_VK_CMD_DESTROY_BUFFER = 0x147,
  FEX_GPU_VK_CMD_DESTROY_IMAGE = 0x148,
  FEX_GPU_VK_CMD_DESTROY_IMAGE_VIEW = 0x149,
};

#define FEX_GPU_VK_BIND_GROUP_FLAG_COMBINED_IMAGE_SAMPLER 1u
#define FEX_GPU_VK_RENDER_PASS_FLAG_OFFSCREEN 1u
#define FEX_GPU_VK_RENDER_PASS_FLAG_LOAD_COLOR 2u
#define FEX_GPU_VK_BIND_GROUP_FLAG_DYNAMIC_OFFSET 2u
#define FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_BUFFER 4u
#define FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLER_ONLY 8u
#define FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLED_IMAGE_ONLY 16u
#define FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_IMAGE 32u
#define FEX_GPU_VK_COPY_FLAG_BLOCK_COMPRESSED 1u
#define FEX_GPU_VK_BLIT_FILTER_LINEAR 1u
#define FEX_GPU_VK_RENDER_PASS_MRT_FLAG_LOAD_COLOR 1u
#define FEX_GPU_VK_RENDER_PASS_MRT_FLAG_HAS_DEPTH 2u

typedef struct FexGpuVkCmdCreateInstance {
  FexGpuCmdHeader hdr;
  uint32_t instance_id;
  uint32_t api_version;
} FexGpuVkCmdCreateInstance;

typedef struct FexGpuVkCmdDestroyInstance {
  FexGpuCmdHeader hdr;
  uint32_t instance_id;
  uint32_t reserved;
} FexGpuVkCmdDestroyInstance;

typedef struct FexGpuVkCmdCreateDevice {
  FexGpuCmdHeader hdr;
  uint32_t device_id;
  uint32_t instance_id;
} FexGpuVkCmdCreateDevice;

typedef struct FexGpuVkCmdDestroyDevice {
  FexGpuCmdHeader hdr;
  uint32_t device_id;
  uint32_t reserved;
} FexGpuVkCmdDestroyDevice;

typedef struct FexGpuVkCmdCreateSwapchain {
  FexGpuCmdHeader hdr;
  uint32_t swapchain_id;
  int32_t disp_handle;
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t image_count;
} FexGpuVkCmdCreateSwapchain;

typedef struct FexGpuVkCmdCreateShaderModule {
  FexGpuCmdHeader hdr;
  uint32_t shader_id;
  uint32_t device_id;
  uint32_t staging_offset;
  uint32_t code_size_bytes;
} FexGpuVkCmdCreateShaderModule;

typedef struct FexGpuVkCmdDestroyShaderModule {
  FexGpuCmdHeader hdr;
  uint32_t shader_id;
  uint32_t device_id;
} FexGpuVkCmdDestroyShaderModule;

typedef struct FexGpuVkCmdCreateBuffer {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t device_id;
  uint64_t size_bytes;
  uint32_t usage;
  uint32_t reserved;
} FexGpuVkCmdCreateBuffer;

typedef struct FexGpuVkCmdDestroyBuffer {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t device_id;
} FexGpuVkCmdDestroyBuffer;

typedef struct FexGpuVkCmdDestroyImage {
  FexGpuCmdHeader hdr;
  uint32_t image_id;
  uint32_t device_id;
} FexGpuVkCmdDestroyImage;

typedef struct FexGpuVkCmdDestroyImageView {
  FexGpuCmdHeader hdr;
  uint32_t view_id;
  uint32_t device_id;
} FexGpuVkCmdDestroyImageView;

typedef struct FexGpuVkCmdUploadStaging {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t staging_offset;
  uint64_t dst_offset;
  uint64_t size_bytes;
} FexGpuVkCmdUploadStaging;

typedef struct FexGpuVkCmdCreateImage {
  FexGpuCmdHeader hdr;
  uint32_t image_id;
  uint32_t device_id;
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t usage;
} FexGpuVkCmdCreateImage;

typedef struct FexGpuVkCmdCreateImageView {
  FexGpuCmdHeader hdr;
  uint32_t view_id;
  uint32_t image_id;
  uint32_t format;
  uint32_t aspect_mask;
} FexGpuVkCmdCreateImageView;

typedef struct FexGpuVkCmdCreatePipelineLayout {
  FexGpuCmdHeader hdr;
  uint32_t layout_id;
  uint32_t device_id;
  uint32_t set_layout_count;
  uint32_t set_layout0;
} FexGpuVkCmdCreatePipelineLayout;

typedef struct FexGpuVkCmdCreateBindGroup {
  FexGpuCmdHeader hdr;
  uint32_t bind_group_id;
  uint32_t layout_id;
  uint32_t binding;
  uint32_t buffer_id;
  uint64_t offset;
  uint64_t range;
} FexGpuVkCmdCreateBindGroup;

typedef struct FexGpuVkCmdCreateGraphicsPipeline {
  FexGpuCmdHeader hdr;
  uint32_t pipeline_id;
  uint32_t layout_id;
  uint32_t vs_shader_id;
  uint32_t fs_shader_id;
  uint32_t vertex_stride;
  uint32_t attrib_mask;
  uint32_t depth_enable;
  uint32_t cull_mode;
  uint32_t blend_state;
  uint32_t depth_stencil_state;
  uint32_t stencil_front;
  uint32_t stencil_back;
  uint32_t raster_ms_state;
  uint32_t reserved;
} FexGpuVkCmdCreateGraphicsPipeline;

typedef struct FexGpuVkCmdCreateComputePipeline {
  FexGpuCmdHeader hdr;
  uint32_t pipeline_id;
  uint32_t layout_id;
  uint32_t cs_shader_id;
  uint32_t reserved;
} FexGpuVkCmdCreateComputePipeline;

typedef struct FexGpuVkCmdBeginRenderPass {
  FexGpuCmdHeader hdr;
  uint32_t render_pass_id;
  uint32_t framebuffer_id;
  uint32_t width;
  uint32_t height;
  float clear_r;
  float clear_g;
  float clear_b;
  float clear_a;
} FexGpuVkCmdBeginRenderPass;

typedef struct FexGpuVkCmdBindPipeline {
  FexGpuCmdHeader hdr;
  uint32_t bind_point;
  uint32_t pipeline_id;
} FexGpuVkCmdBindPipeline;

typedef struct FexGpuVkCmdBindBindGroup {
  FexGpuCmdHeader hdr;
  uint32_t bind_point;
  uint32_t set_index;
  uint32_t bind_group_id;
  uint32_t dynamic_offset;
} FexGpuVkCmdBindBindGroup;

typedef struct FexGpuVkCmdBindVertexBuffers {
  FexGpuCmdHeader hdr;
  uint32_t first_binding;
  uint32_t binding_count;
  uint32_t buffer_id;
  uint32_t reserved;
  uint64_t offset;
} FexGpuVkCmdBindVertexBuffers;

typedef struct FexGpuVkCmdBindIndexBuffer {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t index_type;
  uint64_t offset;
} FexGpuVkCmdBindIndexBuffer;

typedef struct FexGpuVkCmdDraw {
  FexGpuCmdHeader hdr;
  uint32_t vertex_count;
  uint32_t instance_count;
  uint32_t first_vertex;
  uint32_t first_instance;
} FexGpuVkCmdDraw;

typedef struct FexGpuVkCmdDrawIndexed {
  FexGpuCmdHeader hdr;
  uint32_t index_count;
  uint32_t instance_count;
  uint32_t first_index;
  int32_t vertex_offset;
  uint32_t first_instance;
  uint32_t reserved;
} FexGpuVkCmdDrawIndexed;

typedef struct FexGpuVkCmdDispatch {
  FexGpuCmdHeader hdr;
  uint32_t group_count_x;
  uint32_t group_count_y;
  uint32_t group_count_z;
  uint32_t reserved;
} FexGpuVkCmdDispatch;

typedef struct FexGpuVkCmdEndRenderPass {
  FexGpuCmdHeader hdr;
} FexGpuVkCmdEndRenderPass;

typedef struct FexGpuVkCmdQueueSubmit {
  FexGpuCmdHeader hdr;
  uint32_t queue_id;
  uint32_t cmdbuf_count;
  uint32_t fence_id;
  uint32_t reserved;
} FexGpuVkCmdQueueSubmit;

typedef struct FexGpuVkCmdQueuePresent {
  FexGpuCmdHeader hdr;
  uint32_t swapchain_id;
  uint32_t image_index;
  int32_t disp_handle;
  uint32_t reserved;
} FexGpuVkCmdQueuePresent;

typedef struct FexGpuVkCmdCreateSampler {
  FexGpuCmdHeader hdr;
  uint32_t sampler_id;
  uint32_t mag_filter;
  uint32_t min_filter;
  uint32_t mipmap_mode;
  uint32_t address_u;
  uint32_t address_v;
} FexGpuVkCmdCreateSampler;

typedef struct FexGpuVkCmdCopyBufferToImage {
  FexGpuCmdHeader hdr;
  uint32_t src_buffer_id;
  uint32_t dst_image_id;
  uint32_t src_offset;
  uint32_t bytes_per_row;
  uint32_t width;
  uint32_t height;
  uint32_t mip_level;
  uint32_t array_layer;
} FexGpuVkCmdCopyBufferToImage;

typedef struct FexGpuVkCmdSetViewport {
  FexGpuCmdHeader hdr;
  float x;
  float y;
  float width;
  float height;
  float min_depth;
  float max_depth;
} FexGpuVkCmdSetViewport;

typedef struct FexGpuVkCmdSetScissor {
  FexGpuCmdHeader hdr;
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
} FexGpuVkCmdSetScissor;

typedef struct FexGpuVkCmdUploadImageStaging {
  FexGpuCmdHeader hdr;
  uint32_t image_id;
  uint32_t staging_offset;
  uint32_t data_bytes;
  uint32_t width;
  uint32_t height;
  uint32_t bytes_per_row;
} FexGpuVkCmdUploadImageStaging;

typedef struct FexGpuVkCmdPushConstants {
  FexGpuCmdHeader hdr;
  uint32_t layout_id;
  uint32_t stage_flags;
  uint32_t dst_offset;
  uint32_t data_bytes;
  uint32_t staging_offset;
  uint32_t reserved;
} FexGpuVkCmdPushConstants;

typedef struct FexGpuVkCmdCopyBuffer {
  FexGpuCmdHeader hdr;
  uint32_t src_buffer_id;
  uint32_t dst_buffer_id;
  uint64_t src_offset;
  uint64_t dst_offset;
  uint64_t size_bytes;
} FexGpuVkCmdCopyBuffer;

typedef struct FexGpuVkCmdCopyImage {
  FexGpuCmdHeader hdr;
  uint32_t src_image_id;
  uint32_t dst_image_id;
  uint32_t width;
  uint32_t height;
  uint32_t src_x;
  uint32_t src_y;
  uint32_t dst_x;
  uint32_t dst_y;
} FexGpuVkCmdCopyImage;

typedef struct FexGpuVkCmdSetVertexLayout {
  FexGpuCmdHeader hdr;
  uint32_t pipeline_id;
  uint32_t staging_offset;
  uint16_t binding_count;
  uint16_t attrib_count;
  uint32_t data_bytes;
} FexGpuVkCmdSetVertexLayout;

typedef struct FexGpuVkCmdBlitImage {
  FexGpuCmdHeader hdr;
  uint32_t src_image_id;
  uint32_t dst_image_id;
  int32_t src_x0;
  int32_t src_y0;
  int32_t src_x1;
  int32_t src_y1;
  int32_t dst_x0;
  int32_t dst_y0;
  int32_t dst_x1;
  int32_t dst_y1;
} FexGpuVkCmdBlitImage;

typedef struct FexGpuVkCmdBeginRenderPassMrt {
  FexGpuCmdHeader hdr;
  uint32_t color_count;
  uint32_t color_image_ids[4];
  uint32_t depth_image_id;
  uint32_t width;
  uint32_t height;
  float clear_r;
  float clear_g;
  float clear_b;
  float clear_a;
} FexGpuVkCmdBeginRenderPassMrt;

typedef struct FexGpuVkCmdDrawIndirect {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t reserved;
  uint64_t offset;
  uint32_t draw_count;
  uint32_t stride;
} FexGpuVkCmdDrawIndirect;

typedef struct FexGpuVkCmdDrawIndexedIndirect {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t reserved;
  uint64_t offset;
  uint32_t draw_count;
  uint32_t stride;
} FexGpuVkCmdDrawIndexedIndirect;

typedef struct FexGpuVkCmdDispatchIndirect {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t reserved;
  uint64_t offset;
} FexGpuVkCmdDispatchIndirect;

typedef struct FexGpuVkCmdSetBlendConstants {
  FexGpuCmdHeader hdr;
  float r;
  float g;
  float b;
  float a;
} FexGpuVkCmdSetBlendConstants;

typedef struct FexGpuVkCmdSetStencilReference {
  FexGpuCmdHeader hdr;
  uint32_t face_mask;
  uint32_t reference;
} FexGpuVkCmdSetStencilReference;

typedef struct FexGpuVkCmdCreateImageExt {
  FexGpuCmdHeader hdr;
  uint32_t image_id;
  uint32_t device_id;
  uint32_t width;
  uint32_t height;
  uint32_t depth_or_layers;
  uint32_t vk_format;
  uint32_t usage;
  uint32_t mip_levels;
  uint32_t image_type;
  uint32_t samples;
} FexGpuVkCmdCreateImageExt;

typedef struct FexGpuVkCmdCreateImageViewExt {
  FexGpuCmdHeader hdr;
  uint32_t view_id;
  uint32_t image_id;
  uint32_t vk_format;
  uint32_t aspect_mask;
  uint32_t view_type;
  uint32_t base_mip_level;
  uint32_t level_count;
  uint32_t base_array_layer;
  uint32_t layer_count;
  uint32_t reserved;
} FexGpuVkCmdCreateImageViewExt;

typedef struct FexGpuVkCmdSetExtendedDynamicState {
  FexGpuCmdHeader hdr;
  uint32_t state_kind;
  uint32_t value0;
  uint32_t value1;
  uint32_t reserved;
} FexGpuVkCmdSetExtendedDynamicState;

typedef struct FexGpuVkCmdCopyImageToBuffer {
  FexGpuCmdHeader hdr;
  uint32_t src_image_id;
  uint32_t dst_buffer_id;
  uint32_t dst_offset;
  uint32_t bytes_per_row;
  uint32_t width;
  uint32_t height;
  uint32_t mip_level;
  uint32_t array_layer;
} FexGpuVkCmdCopyImageToBuffer;

typedef struct FexGpuVkCmdClearColorImage {
  FexGpuCmdHeader hdr;
  uint32_t image_id;
  uint32_t base_mip_level;
  uint32_t level_count;
  uint32_t base_array_layer;
  float r;
  float g;
  float b;
  float a;
} FexGpuVkCmdClearColorImage;

typedef struct FexGpuVkCmdClearDepthStencilImage {
  FexGpuCmdHeader hdr;
  uint32_t image_id;
  uint32_t aspect_mask;
  float depth;
  uint32_t stencil;
  uint32_t base_mip_level;
  uint32_t base_array_layer;
} FexGpuVkCmdClearDepthStencilImage;

typedef struct FexGpuVkCmdClearAttachments {
  FexGpuCmdHeader hdr;
  uint32_t aspect_mask;
  uint32_t color_attachment;
  float r;
  float g;
  float b;
  float a;
  float depth;
  uint32_t stencil;
  int32_t rect_x;
  int32_t rect_y;
  uint32_t rect_w;
  uint32_t rect_h;
} FexGpuVkCmdClearAttachments;

typedef struct FexGpuVkCmdResolveImage {
  FexGpuCmdHeader hdr;
  uint32_t src_image_id;
  uint32_t dst_image_id;
  uint32_t width;
  uint32_t height;
  uint32_t src_x;
  uint32_t src_y;
  uint32_t dst_x;
  uint32_t dst_y;
  uint32_t src_mip_layer;
  uint32_t dst_mip_layer;
} FexGpuVkCmdResolveImage;

typedef struct FexGpuVkCmdSetDepthBias {
  FexGpuCmdHeader hdr;
  float constant_factor;
  float clamp;
  float slope_factor;
  uint32_t reserved;
} FexGpuVkCmdSetDepthBias;

typedef struct FexGpuVkCmdQueryOp {
  FexGpuCmdHeader hdr;
  uint32_t op_kind;
  uint32_t pool_id;
  uint32_t query_type;
  uint32_t first_query;
  uint32_t query_count;
  uint32_t flags;
} FexGpuVkCmdQueryOp;

typedef struct FexGpuVkCmdSetSpecConstants {
  FexGpuCmdHeader hdr;
  uint32_t pipeline_id;
  uint32_t staging_offset;
  uint32_t entry_count;
  uint32_t data_bytes;
} FexGpuVkCmdSetSpecConstants;

typedef struct FexGpuVkCmdBeginRendering {
  FexGpuCmdHeader hdr;
  uint32_t color_count;
  uint32_t color_image_ids[4];
  uint32_t depth_image_id;
  uint32_t width;
  uint32_t height;
  float clear_r;
  float clear_g;
  float clear_b;
  float clear_a;
  float depth_clear;
  uint32_t reserved;
} FexGpuVkCmdBeginRendering;

#ifdef __cplusplus
#define FEX_VK_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define FEX_VK_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateInstance) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateDevice) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateSwapchain) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateShaderModule) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateBuffer) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDestroyBuffer) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDestroyImage) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDestroyImageView) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdUploadStaging) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateBindGroup) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateGraphicsPipeline) == 64, "size 64");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateComputePipeline) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBeginRenderPass) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBindPipeline) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBindBindGroup) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBindVertexBuffers) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBindIndexBuffer) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDraw) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDrawIndexed) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDispatch) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdEndRenderPass) == 8, "size 8");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdQueueSubmit) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdQueuePresent) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateSampler) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCopyBufferToImage) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetViewport) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetScissor) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdUploadImageStaging) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdPushConstants) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCopyBuffer) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCopyImage) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetVertexLayout) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBlitImage) == 48, "size 48");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBeginRenderPassMrt) == 56, "size 56");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDrawIndirect) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDrawIndexedIndirect) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdDispatchIndirect) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetBlendConstants) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetStencilReference) == 16, "size 16");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateImageExt) == 48, "size 48");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCreateImageViewExt) == 48, "size 48");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetExtendedDynamicState) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdCopyImageToBuffer) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdClearColorImage) == 40, "size 40");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdClearDepthStencilImage) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdClearAttachments) == 56, "size 56");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdResolveImage) == 48, "size 48");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetDepthBias) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdQueryOp) == 32, "size 32");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdSetSpecConstants) == 24, "size 24");
FEX_VK_STATIC_ASSERT(sizeof(FexGpuVkCmdBeginRendering) == 64, "size 64");

#undef FEX_VK_STATIC_ASSERT

#ifdef __cplusplus
}
#endif
