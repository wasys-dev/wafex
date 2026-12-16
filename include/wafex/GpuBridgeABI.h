// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FEX_GPU_ABI_VERSION 1u
#define FEX_GPU_RING_MAGIC 0x46475055u /* 'FGPU' */
#define FEX_GPU_CMD_ALIGN 8u

enum FexGpuSubmitFlags {
  FEX_GPU_SUBMIT_NONE = 0u,
  FEX_GPU_SUBMIT_PRESENT = 1u << 0,
  FEX_GPU_SUBMIT_SYNC = 1u << 1,
};

enum FexGpuOpcode {
  FEX_GPU_CMD_NOP = 0,
  FEX_GPU_CMD_VIEWPORT = 1,
  FEX_GPU_CMD_CLEAR_COLOR = 2,
  FEX_GPU_CMD_CLEAR = 3,
  FEX_GPU_CMD_CREATE_SHADER = 4,
  FEX_GPU_CMD_CREATE_PROGRAM = 5,
  FEX_GPU_CMD_LINK_PROGRAM = 6,
  FEX_GPU_CMD_USE_PROGRAM = 7,
  FEX_GPU_CMD_CREATE_BUFFER = 8,
  FEX_GPU_CMD_BUFFER_DATA_STAGING = 9,
  FEX_GPU_CMD_VERTEX_ATTRIB_PTR = 10,
  FEX_GPU_CMD_CREATE_TEXTURE_2D = 11,
  FEX_GPU_CMD_TEX_IMAGE_STAGING = 12,
  FEX_GPU_CMD_DRAW_ARRAYS = 13,
  FEX_GPU_CMD_DRAW_ELEMENTS = 14,
  FEX_GPU_CMD_SWAP_BUFFERS = 15,
  FEX_GPU_CMD_ENABLE = 0x20,
  FEX_GPU_CMD_DISABLE = 0x21,
  FEX_GPU_CMD_DEPTH_FUNC = 0x22,
  FEX_GPU_CMD_BLEND_FUNC = 0x23,
  FEX_GPU_CMD_SCISSOR = 0x24,
  FEX_GPU_CMD_UNIFORM_MAT4FV = 0x25,
  FEX_GPU_CMD_UNIFORM_4FV = 0x26,
  FEX_GPU_CMD_UNIFORM_1I = 0x27,
  FEX_GPU_CMD_ACTIVE_TEXTURE = 0x28,
  FEX_GPU_CMD_TEX_PARAMETERI = 0x29,
  FEX_GPU_CMD_GEN_VERTEX_ARRAYS = 0x2A,
  FEX_GPU_CMD_BIND_VERTEX_ARRAY = 0x2B,
  FEX_GPU_CMD_REGISTER_UNIFORM = 0x2C,
  FEX_GPU_CMD_BIND_ATTRIB_LOCATION = 0x2D,
  FEX_GPU_CMD_ENABLE_VERTEX_ATTRIB = 0x2E,
  FEX_GPU_CMD_GEN_FRAMEBUFFERS = 0x2F,
  FEX_GPU_CMD_BIND_FRAMEBUFFER = 0x30,
  FEX_GPU_CMD_FRAMEBUFFER_TEXTURE_2D = 0x31,
  FEX_GPU_CMD_TEX_SUB_IMAGE_STAGING = 0x32,
  FEX_GPU_CMD_DELETE_RESOURCE = 0x33,
  FEX_GPU_CMD_CULL_FRONT_FACE = 0x34,
  FEX_GPU_CMD_UNIFORM_1F_2F_3F = 0x35,
  FEX_GPU_GL_CMD_DRAW_ARRAYS_INSTANCED = 0x36,
  FEX_GPU_GL_CMD_DRAW_ELEMENTS_INSTANCED = 0x37,
  FEX_GPU_GL_CMD_VERTEX_ATTRIB_DIVISOR = 0x38,
  FEX_GPU_GL_CMD_GENERATE_MIPMAP = 0x39,
};

#define FEX_GPU_GL_CMD_BIND_ATTRIB_LOCATION FEX_GPU_CMD_BIND_ATTRIB_LOCATION
#define FEX_GPU_GL_CMD_ENABLE_VERTEX_ATTRIB FEX_GPU_CMD_ENABLE_VERTEX_ATTRIB

typedef struct FexGpuCmdRingHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t data_offset;
  uint32_t data_bytes;
  uint32_t read_offset;
  uint32_t write_offset;
  uint32_t submit_seq;
  uint32_t reserved;
} FexGpuCmdRingHeader;

typedef struct FexGpuCmdHeader {
  uint16_t type;
  uint16_t flags;
  uint32_t size_bytes;
} FexGpuCmdHeader;

typedef struct FexGpuCmdViewport {
  FexGpuCmdHeader hdr;
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
} FexGpuCmdViewport;

typedef struct FexGpuCmdClearColor {
  FexGpuCmdHeader hdr;
  float r;
  float g;
  float b;
  float a;
} FexGpuCmdClearColor;

typedef struct FexGpuCmdClear {
  FexGpuCmdHeader hdr;
  uint32_t mask;
  uint32_t reserved;
} FexGpuCmdClear;

typedef struct FexGpuCmdCreateShader {
  FexGpuCmdHeader hdr;
  uint32_t shader_id;
  uint32_t shader_type;
  uint32_t staging_offset;
  uint32_t src_bytes;
} FexGpuCmdCreateShader;

typedef struct FexGpuCmdCreateProgram {
  FexGpuCmdHeader hdr;
  uint32_t program_id;
  uint32_t reserved;
} FexGpuCmdCreateProgram;

typedef struct FexGpuCmdLinkProgram {
  FexGpuCmdHeader hdr;
  uint32_t program_id;
  uint32_t vs_id;
  uint32_t fs_id;
  uint32_t reserved;
} FexGpuCmdLinkProgram;

typedef struct FexGpuCmdUseProgram {
  FexGpuCmdHeader hdr;
  uint32_t program_id;
  uint32_t reserved;
} FexGpuCmdUseProgram;

typedef struct FexGpuCmdCreateBuffer {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t target;
} FexGpuCmdCreateBuffer;

typedef struct FexGpuCmdBufferDataStaging {
  FexGpuCmdHeader hdr;
  uint32_t buffer_id;
  uint32_t target;
  uint32_t staging_offset;
  uint32_t data_bytes;
  uint32_t usage;
  uint32_t reserved;
} FexGpuCmdBufferDataStaging;

typedef struct FexGpuCmdVertexAttribPtr {
  FexGpuCmdHeader hdr;
  uint32_t index;
  int32_t size;
  uint32_t type;
  uint8_t normalized;
  uint8_t pad[3];
  uint32_t stride;
  uint32_t offset;
  uint32_t buffer_id;
  uint32_t reserved;
} FexGpuCmdVertexAttribPtr;

typedef struct FexGpuCmdCreateTexture2D {
  FexGpuCmdHeader hdr;
  uint32_t texture_id;
  uint32_t target;
} FexGpuCmdCreateTexture2D;

typedef struct FexGpuCmdTexImageStaging {
  FexGpuCmdHeader hdr;
  uint32_t texture_id;
  uint32_t target;
  int32_t level;
  uint32_t internal_format;
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t type;
  uint32_t staging_offset;
  uint32_t data_bytes;
} FexGpuCmdTexImageStaging;

typedef struct FexGpuCmdDrawArrays {
  FexGpuCmdHeader hdr;
  uint32_t mode;
  int32_t first;
  uint32_t count;
  uint32_t reserved;
} FexGpuCmdDrawArrays;

typedef struct FexGpuCmdDrawElements {
  FexGpuCmdHeader hdr;
  uint32_t mode;
  uint32_t count;
  uint32_t index_type;
  uint32_t index_offset;
} FexGpuCmdDrawElements;

typedef struct FexGpuCmdSwapBuffers {
  FexGpuCmdHeader hdr;
  int32_t disp_handle;
  uint32_t swap_interval;
} FexGpuCmdSwapBuffers;

typedef struct FexGpuCmdCapState {
  FexGpuCmdHeader hdr;
  uint32_t cap;
  uint32_t reserved;
} FexGpuCmdCapState;

typedef struct FexGpuCmdDepthFunc {
  FexGpuCmdHeader hdr;
  uint32_t func;
  uint32_t reserved;
} FexGpuCmdDepthFunc;

typedef struct FexGpuCmdBlendFunc {
  FexGpuCmdHeader hdr;
  uint32_t sfactor;
  uint32_t dfactor;
} FexGpuCmdBlendFunc;

typedef struct FexGpuCmdScissor {
  FexGpuCmdHeader hdr;
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
} FexGpuCmdScissor;

typedef struct FexGpuCmdUniformMat4fv {
  FexGpuCmdHeader hdr;
  int32_t location;
  uint32_t count;
  uint8_t transpose;
  uint8_t pad[3];
  uint32_t staging_offset;
} FexGpuCmdUniformMat4fv;

typedef struct FexGpuCmdUniform4fv {
  FexGpuCmdHeader hdr;
  int32_t location;
  uint32_t count;
  float v0;
  float v1;
  float v2;
  float v3;
} FexGpuCmdUniform4fv;

typedef struct FexGpuCmdUniform1i {
  FexGpuCmdHeader hdr;
  int32_t location;
  int32_t v0;
} FexGpuCmdUniform1i;

typedef struct FexGpuCmdActiveTexture {
  FexGpuCmdHeader hdr;
  uint32_t texture_unit;
  uint32_t reserved;
} FexGpuCmdActiveTexture;

typedef struct FexGpuCmdTexParameteri {
  FexGpuCmdHeader hdr;
  uint32_t target;
  uint32_t pname;
  int32_t param;
  uint32_t reserved;
} FexGpuCmdTexParameteri;

typedef struct FexGpuCmdVertexArray {
  FexGpuCmdHeader hdr;
  uint32_t vao_id;
  uint32_t reserved;
} FexGpuCmdVertexArray;

typedef struct FexGpuCmdRegisterUniform {
  FexGpuCmdHeader hdr;
  uint32_t program_id;
  int32_t location;
  uint32_t staging_offset;
  uint32_t name_bytes;
} FexGpuCmdRegisterUniform;

typedef struct FexGpuCmdBindAttribLocation {
  FexGpuCmdHeader hdr;
  uint32_t program;
  uint32_t index;
  uint32_t name_staging_offset;
  uint32_t name_len;
} FexGpuCmdBindAttribLocation;

typedef struct FexGpuCmdEnableVertexAttrib {
  FexGpuCmdHeader hdr;
  uint32_t index;
  uint32_t enable;
} FexGpuCmdEnableVertexAttrib;

typedef struct FexGpuCmdGenFramebuffers {
  FexGpuCmdHeader hdr;
  uint32_t fbo_id;
  uint32_t reserved;
} FexGpuCmdGenFramebuffers;

typedef struct FexGpuCmdBindFramebuffer {
  FexGpuCmdHeader hdr;
  uint32_t target;
  uint32_t fbo_id;
} FexGpuCmdBindFramebuffer;

typedef struct FexGpuCmdFramebufferTexture2D {
  FexGpuCmdHeader hdr;
  uint32_t target;
  uint32_t attachment;
  uint32_t textarget;
  uint32_t texture_id;
  int32_t level;
  uint32_t reserved;
} FexGpuCmdFramebufferTexture2D;

typedef struct FexGpuCmdTexSubImageStaging {
  FexGpuCmdHeader hdr;
  uint32_t texture_id;
  uint32_t target;
  int32_t level;
  int32_t xoffset;
  int32_t yoffset;
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t tex_type;
  uint32_t staging_offset;
  uint32_t data_bytes;
  uint32_t reserved;
} FexGpuCmdTexSubImageStaging;

typedef struct FexGpuCmdDeleteResource {
  FexGpuCmdHeader hdr;
  uint32_t kind;
  uint32_t id;
} FexGpuCmdDeleteResource;

typedef struct FexGpuCmdCullFrontFace {
  FexGpuCmdHeader hdr;
  uint32_t op;
  uint32_t mode;
} FexGpuCmdCullFrontFace;

typedef struct FexGpuCmdUniform1f2f3f {
  FexGpuCmdHeader hdr;
  int32_t location;
  uint32_t count;
  float v0;
  float v1;
  float v2;
  uint32_t component_count;
} FexGpuCmdUniform1f2f3f;

typedef struct FexGpuCmdDrawArraysInstanced {
  FexGpuCmdHeader hdr;
  uint32_t mode;
  int32_t first;
  uint32_t count;
  uint32_t instance_count;
} FexGpuCmdDrawArraysInstanced;

typedef struct FexGpuCmdDrawElementsInstanced {
  FexGpuCmdHeader hdr;
  uint32_t mode;
  uint32_t count;
  uint32_t index_type;
  uint32_t index_offset;
  uint32_t instance_count;
  uint32_t reserved;
} FexGpuCmdDrawElementsInstanced;

typedef struct FexGpuCmdVertexAttribDivisor {
  FexGpuCmdHeader hdr;
  uint32_t index;
  uint32_t divisor;
} FexGpuCmdVertexAttribDivisor;

typedef struct FexGpuCmdGenerateMipmap {
  FexGpuCmdHeader hdr;
  uint32_t target;
  uint32_t reserved;
} FexGpuCmdGenerateMipmap;

#ifdef __cplusplus
#define FEX_GPU_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define FEX_GPU_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdRingHeader) == 32, "FexGpuCmdRingHeader must be 32 bytes");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, magic) == 0, "magic offset must be 0");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, version) == 4, "version offset must be 4");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, data_offset) == 8, "data_offset offset must be 8");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, data_bytes) == 12, "data_bytes offset must be 12");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, read_offset) == 16, "read_offset offset must be 16");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, write_offset) == 20, "write_offset offset must be 20");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, submit_seq) == 24, "submit_seq offset must be 24");
FEX_GPU_STATIC_ASSERT(offsetof(FexGpuCmdRingHeader, reserved) == 28, "reserved offset must be 28");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdHeader) == 8, "FexGpuCmdHeader must be 8 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdViewport) == 24, "FexGpuCmdViewport must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdClearColor) == 24, "FexGpuCmdClearColor must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdClear) == 16, "FexGpuCmdClear must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdCreateShader) == 24, "FexGpuCmdCreateShader must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdCreateProgram) == 16, "FexGpuCmdCreateProgram must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdLinkProgram) == 24, "FexGpuCmdLinkProgram must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdUseProgram) == 16, "FexGpuCmdUseProgram must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdCreateBuffer) == 16, "FexGpuCmdCreateBuffer must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdBufferDataStaging) == 32, "FexGpuCmdBufferDataStaging must be 32 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdVertexAttribPtr) == 40, "FexGpuCmdVertexAttribPtr must be 40 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdCreateTexture2D) == 16, "FexGpuCmdCreateTexture2D must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdTexImageStaging) == 48, "FexGpuCmdTexImageStaging must be 48 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdDrawArrays) == 24, "FexGpuCmdDrawArrays must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdDrawElements) == 24, "FexGpuCmdDrawElements must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdSwapBuffers) == 16, "FexGpuCmdSwapBuffers must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdCapState) == 16, "FexGpuCmdCapState must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdDepthFunc) == 16, "FexGpuCmdDepthFunc must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdBlendFunc) == 16, "FexGpuCmdBlendFunc must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdScissor) == 24, "FexGpuCmdScissor must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdUniformMat4fv) == 24, "FexGpuCmdUniformMat4fv must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdUniform4fv) == 32, "FexGpuCmdUniform4fv must be 32 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdUniform1i) == 16, "FexGpuCmdUniform1i must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdActiveTexture) == 16, "FexGpuCmdActiveTexture must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdTexParameteri) == 24, "FexGpuCmdTexParameteri must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdVertexArray) == 16, "FexGpuCmdVertexArray must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdRegisterUniform) == 24, "FexGpuCmdRegisterUniform must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdBindAttribLocation) == 24, "FexGpuCmdBindAttribLocation must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdEnableVertexAttrib) == 16, "FexGpuCmdEnableVertexAttrib must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdGenFramebuffers) == 16, "FexGpuCmdGenFramebuffers must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdBindFramebuffer) == 16, "FexGpuCmdBindFramebuffer must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdFramebufferTexture2D) == 32, "FexGpuCmdFramebufferTexture2D must be 32 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdTexSubImageStaging) == 56, "FexGpuCmdTexSubImageStaging must be 56 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdDeleteResource) == 16, "FexGpuCmdDeleteResource must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdCullFrontFace) == 16, "FexGpuCmdCullFrontFace must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdUniform1f2f3f) == 32, "FexGpuCmdUniform1f2f3f must be 32 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdDrawArraysInstanced) == 24, "FexGpuCmdDrawArraysInstanced must be 24 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdDrawElementsInstanced) == 32, "FexGpuCmdDrawElementsInstanced must be 32 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdVertexAttribDivisor) == 16, "FexGpuCmdVertexAttribDivisor must be 16 bytes");
FEX_GPU_STATIC_ASSERT(sizeof(FexGpuCmdGenerateMipmap) == 16, "FexGpuCmdGenerateMipmap must be 16 bytes");

#undef FEX_GPU_STATIC_ASSERT

#if defined(__wasm__)
#ifndef WAFEX_GPU_IMPORT_MODULE
#define WAFEX_GPU_IMPORT_MODULE "wasm_gpu_v1"
#endif

__attribute__((import_module(WAFEX_GPU_IMPORT_MODULE), import_name("context_create")))
int32_t fex_gpu_context_create(int32_t disp_handle, uint64_t cmd_ring_ptr,
                               uint32_t cmd_ring_bytes, uint64_t staging_ptr,
                               uint32_t staging_bytes);

__attribute__((import_module(WAFEX_GPU_IMPORT_MODULE), import_name("context_destroy")))
int32_t fex_gpu_context_destroy(int32_t ctx_handle);

__attribute__((import_module(WAFEX_GPU_IMPORT_MODULE), import_name("submit")))
int32_t fex_gpu_submit(int32_t ctx_handle, uint32_t write_offset, uint32_t flags);
#else
typedef struct FexGpuHostDispatch {
  int32_t (*context_create)(int32_t disp_handle, uint64_t cmd_ring_ptr,
                            uint32_t cmd_ring_bytes, uint64_t staging_ptr,
                            uint32_t staging_bytes, void* userdata);
  int32_t (*context_destroy)(int32_t ctx_handle, void* userdata);
  int32_t (*submit)(int32_t ctx_handle, uint32_t write_offset, uint32_t flags, void* userdata);
  void* userdata;
} FexGpuHostDispatch;

void fex_gpu_set_host_dispatch(const FexGpuHostDispatch* dispatch);

int32_t fex_gpu_context_create(int32_t disp_handle, uint64_t cmd_ring_ptr,
                               uint32_t cmd_ring_bytes, uint64_t staging_ptr,
                               uint32_t staging_bytes);
int32_t fex_gpu_context_destroy(int32_t ctx_handle);
int32_t fex_gpu_submit(int32_t ctx_handle, uint32_t write_offset, uint32_t flags);
#endif

#ifdef __cplusplus
}
#endif
