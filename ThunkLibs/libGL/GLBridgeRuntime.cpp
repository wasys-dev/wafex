// SPDX-License-Identifier: MIT
#include "GLBridgeRuntime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

std::mutex g_gpu_mutex;
fex::gpu::GpuContextState* g_current_ctx = nullptr;
fex::gpu::ClientArrayReadFn g_client_array_reader = nullptr;

#if !defined(__wasm__)
FexGpuHostDispatch g_gpu_host_dispatch{};
#endif

constexpr uint32_t AlignUp8(uint32_t v) noexcept {
  return (v + 7u) & ~7u;
}

bool ReadClientArrayBytes(void* dst, uint64_t addr, size_t bytes) noexcept {
  if (!dst || addr == 0 || bytes == 0) {
    return false;
  }
  fex::gpu::ClientArrayReadFn reader = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    reader = g_client_array_reader;
  }
  if (reader) {
    return reader(dst, addr, bytes);
  }
#if !defined(__wasm__)
  std::memcpy(dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), bytes);
  return true;
#else
  return false;
#endif
}

} // namespace

#if !defined(__wasm__)
extern "C" {

void fex_gpu_set_host_dispatch(const FexGpuHostDispatch* dispatch) {
  std::lock_guard<std::mutex> lock(g_gpu_mutex);
  if (dispatch) {
    g_gpu_host_dispatch = *dispatch;
  } else {
    g_gpu_host_dispatch = FexGpuHostDispatch{};
  }
}

__attribute__((weak))
int32_t fex_gpu_context_create(int32_t disp_handle, uint64_t cmd_ring_ptr,
                               uint32_t cmd_ring_bytes, uint64_t staging_ptr,
                               uint32_t staging_bytes) {
  FexGpuHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    dispatch = g_gpu_host_dispatch;
  }
  if (dispatch.context_create) {
    return dispatch.context_create(disp_handle, cmd_ring_ptr, cmd_ring_bytes,
                                   staging_ptr, staging_bytes, dispatch.userdata);
  }
  static std::atomic<int32_t> next_ctx{1};
  return next_ctx.fetch_add(1, std::memory_order_relaxed);
}

__attribute__((weak))
int32_t fex_gpu_context_destroy(int32_t ctx_handle) {
  FexGpuHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    dispatch = g_gpu_host_dispatch;
  }
  if (dispatch.context_destroy) {
    return dispatch.context_destroy(ctx_handle, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_gpu_submit(int32_t ctx_handle, uint32_t write_offset, uint32_t flags) {
  FexGpuHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    dispatch = g_gpu_host_dispatch;
  }
  if (dispatch.submit) {
    return dispatch.submit(ctx_handle, write_offset, flags, dispatch.userdata);
  }
  return 0;
}

} // extern "C"
#endif

namespace fex::gpu {

struct ProgramAttachments {
  uint32_t vs_id = 0;
  uint32_t fs_id = 0;
};

struct GpuContextState {
  int32_t disp_handle = 0;
  int32_t ctx_handle = 0;
  uint32_t swap_interval = 1;
  std::vector<uint8_t> ring_storage;
  std::vector<uint8_t> staging_storage;
  uint32_t staging_offset = 0;

  uint32_t next_shader_id = 1;
  uint32_t next_program_id = 1;
  uint32_t next_buffer_id = 1;
  uint32_t next_texture_id = 1;
  uint32_t next_vao_id = 1;
  uint32_t next_fbo_id = 1;
  uint32_t next_list_id = 1;
  uint32_t bound_array_buffer = 0;
  uint32_t bound_element_buffer = 0;
  uint32_t bound_texture_2d = 0;
  uint32_t bound_framebuffer = 0;
  uint32_t current_program = 0;
  int32_t viewport[4] = {0, 0, 0, 0};

  struct VertexAttribState {
    GLint size = 0;
    GLenum type = 0;
    GLboolean normalized = 0;
    GLsizei stride = 0;
    uint64_t guest_ptr = 0;
    uint32_t buffer_id = 0;
    bool enabled = false;
  };
  std::array<VertexAttribState, 16> vertex_attribs{};

  // GL 1.x fixed-function state.
  struct GL1Vert {
    float x, y, z;
    float nx, ny, nz;
  };
  struct GL1Chunk {
    float rgba[4] = {0.8f, 0.8f, 0.8f, 1.0f};
    std::vector<GL1Vert> verts;
    GLuint vbo = 0;
  };
  struct GL1DisplayList {
    std::vector<GL1Chunk> chunks;
  };

  GLenum matrix_mode = 0x1700u; // GL_MODELVIEW
  std::vector<std::array<float, 16>> mv_stack = {{
      1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1,
  }};
  std::vector<std::array<float, 16>> proj_stack = {{
      1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1,
  }};
  float light0_pos[4] = {0.0f, 0.0f, 1.0f, 0.0f};
  float material_rgba[4] = {0.8f, 0.8f, 0.8f, 1.0f};
  GLuint recording_list = 0;
  GLenum recording_mode = 0;
  bool in_begin = false;
  GLenum begin_mode = 0;
  float cur_normal[3] = {0.0f, 0.0f, 1.0f};
  std::vector<GL1Vert> prim_verts;
  std::unordered_map<GLuint, GL1DisplayList> display_lists;
  GLuint gl1_program = 0;
  GLint gl1_loc_proj = -1;
  GLint gl1_loc_mv = -1;
  GLint gl1_loc_light = -1;
  GLint gl1_loc_color = -1;

  std::unordered_map<uint32_t, uint32_t> shader_types;
  std::unordered_map<uint32_t, ProgramAttachments> programs;
  std::unordered_map<uint32_t, std::unordered_map<std::string, GLint>> program_uniforms;
  std::vector<uint8_t> client_array_scratch;
  std::vector<uint8_t> client_index_scratch;

  FexGpuCmdRingHeader* Header() noexcept {
    return reinterpret_cast<FexGpuCmdRingHeader*>(ring_storage.data());
  }

  const FexGpuCmdRingHeader* Header() const noexcept {
    return reinterpret_cast<const FexGpuCmdRingHeader*>(ring_storage.data());
  }

  uint8_t* RingData() noexcept {
    return ring_storage.data() + sizeof(FexGpuCmdRingHeader);
  }

  int32_t SubmitLocked(uint32_t flags) {
    auto* hdr = Header();
    if (!hdr || ctx_handle <= 0) {
      return -1;
    }
    if (hdr->read_offset == hdr->write_offset && (flags & FEX_GPU_SUBMIT_PRESENT) == 0u) {
      return 0;
    }
    ++hdr->submit_seq;
    const int32_t rc = fex_gpu_submit(ctx_handle, hdr->write_offset, flags);
    if (rc >= 0) {
      // If a host mock did not advance read_offset itself, keep it coherent.
      hdr->read_offset = hdr->write_offset;
    }
    return rc;
  }

  bool EnqueueRaw(uint16_t type, uint16_t flags, const void* packet, uint32_t size_bytes) {
    auto* hdr = Header();
    if (!hdr || size_bytes < sizeof(FexGpuCmdHeader) || (size_bytes % FEX_GPU_CMD_ALIGN) != 0u) {
      return false;
    }
    const uint32_t cap = hdr->data_bytes;
    if (size_bytes >= cap) {
      return false;
    }

    auto has_space = [&](uint32_t r, uint32_t w) -> bool {
      if (w >= r) {
        const uint32_t tail = cap - w;
        if (size_bytes <= tail) {
          return !(w + size_bytes == cap && r == 0u);
        }
        return r > size_bytes;
      }
      return (r - w) > size_bytes;
    };

    if (!has_space(hdr->read_offset, hdr->write_offset)) {
      if (SubmitLocked(FEX_GPU_SUBMIT_SYNC) < 0) {
        return false;
      }
    }

    const uint32_t w = hdr->write_offset;
    const uint32_t tail = cap - w;
    if (size_bytes > tail) {
      // Emit NOP padding to wrap cleanly to offset 0.
      FexGpuCmdHeader nop{};
      nop.type = FEX_GPU_CMD_NOP;
      nop.flags = 0;
      nop.size_bytes = tail;
      std::memcpy(RingData() + w, &nop, sizeof(nop));
      if (tail > sizeof(nop)) {
        std::memset(RingData() + w + sizeof(nop), 0, tail - sizeof(nop));
      }
      hdr->write_offset = 0u;
    }

    const uint32_t dst_off = hdr->write_offset;
    std::memcpy(RingData() + dst_off, packet, size_bytes);
    auto* pkt_hdr = reinterpret_cast<FexGpuCmdHeader*>(RingData() + dst_off);
    pkt_hdr->type = type;
    pkt_hdr->flags = flags;
    pkt_hdr->size_bytes = size_bytes;
    hdr->write_offset = (dst_off + size_bytes) % cap;
    return true;
  }

  template <typename T>
  bool Enqueue(uint16_t type, T pkt, uint16_t flags = 0) {
    static_assert(sizeof(T) >= sizeof(FexGpuCmdHeader) && (sizeof(T) % FEX_GPU_CMD_ALIGN) == 0);
    pkt.hdr.type = type;
    pkt.hdr.flags = flags;
    pkt.hdr.size_bytes = static_cast<uint32_t>(sizeof(T));
    return EnqueueRaw(type, flags, &pkt, static_cast<uint32_t>(sizeof(T)));
  }

  uint32_t AllocStaging(const void* data, uint32_t bytes) {
    if (bytes > std::numeric_limits<uint32_t>::max() - 7u) {
      return UINT32_MAX;
    }
    const uint32_t aligned = AlignUp8(bytes == 0u ? 8u : bytes);
    if (aligned > staging_storage.size()) {
      return UINT32_MAX;
    }
    if (staging_offset + aligned > staging_storage.size()) {
      if (SubmitLocked(FEX_GPU_SUBMIT_SYNC) < 0) {
        return UINT32_MAX;
      }
      staging_offset = 0u;
    }
    const uint32_t off = staging_offset;
    if (data && bytes > 0u) {
      std::memcpy(staging_storage.data() + off, data, bytes);
    }
    staging_offset += aligned;
    return off;
  }
};

GpuContextState* CreateGpuContext(int32_t disp_handle, const GpuBridgeConfig& cfg) {
  const uint32_t data_bytes = std::max<uint32_t>(256u, AlignUp8(cfg.cmd_ring_data_bytes));
  const uint32_t staging_bytes = std::max<uint32_t>(256u, AlignUp8(cfg.staging_bytes));

  auto* ctx = new GpuContextState();
  ctx->disp_handle = disp_handle;
  ctx->ring_storage.assign(sizeof(FexGpuCmdRingHeader) + data_bytes, 0u);
  ctx->staging_storage.assign(staging_bytes, 0u);

  auto* hdr = ctx->Header();
  hdr->magic = FEX_GPU_RING_MAGIC;
  hdr->version = FEX_GPU_ABI_VERSION;
  hdr->data_offset = static_cast<uint32_t>(sizeof(FexGpuCmdRingHeader));
  hdr->data_bytes = data_bytes;
  hdr->read_offset = 0u;
  hdr->write_offset = 0u;
  hdr->submit_seq = 0u;

  const int32_t handle = fex_gpu_context_create(
      disp_handle,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx->ring_storage.data())),
      static_cast<uint32_t>(ctx->ring_storage.size()),
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx->staging_storage.data())),
      static_cast<uint32_t>(ctx->staging_storage.size()));
  if (handle <= 0) {
    delete ctx;
    return nullptr;
  }
  ctx->ctx_handle = handle;
  return ctx;
}

void DestroyGpuContext(GpuContextState* ctx) {
  if (!ctx) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    if (g_current_ctx == ctx) {
      g_current_ctx = nullptr;
    }
  }
  if (ctx->ctx_handle > 0) {
    fex_gpu_context_destroy(ctx->ctx_handle);
  }
  delete ctx;
}

void MakeGpuContextCurrent(GpuContextState* ctx) {
  std::lock_guard<std::mutex> lock(g_gpu_mutex);
  g_current_ctx = ctx;
}

GpuContextState* GetCurrentGpuContext() noexcept {
  std::lock_guard<std::mutex> lock(g_gpu_mutex);
  return g_current_ctx;
}

int32_t GetGpuContextHandle(const GpuContextState* ctx) noexcept {
  return ctx ? ctx->ctx_handle : 0;
}

int32_t GetGpuContextDispHandle(const GpuContextState* ctx) noexcept {
  return ctx ? ctx->disp_handle : 0;
}

const FexGpuCmdRingHeader* GetGpuCmdRingHeader(const GpuContextState* ctx) noexcept {
  return ctx ? ctx->Header() : nullptr;
}

uint32_t GetGpuStagingOffset(const GpuContextState* ctx) noexcept {
  return ctx ? ctx->staging_offset : 0u;
}

int32_t SubmitGpuContext(GpuContextState* ctx, uint32_t flags) {
  if (!ctx) {
    return -1;
  }
  return ctx->SubmitLocked(flags);
}

void SetGpuSwapInterval(GpuContextState* ctx, uint32_t interval) noexcept {
  if (ctx) {
    ctx->swap_interval = interval;
  }
}

void SetClientArrayReader(ClientArrayReadFn reader) noexcept {
  std::lock_guard<std::mutex> lock(g_gpu_mutex);
  g_client_array_reader = reader;
}

void ResetGpuBridgeForTesting() noexcept {
  std::lock_guard<std::mutex> lock(g_gpu_mutex);
  g_current_ctx = nullptr;
  g_client_array_reader = nullptr;
#if !defined(__wasm__)
  g_gpu_host_dispatch = FexGpuHostDispatch{};
#endif
}

} // namespace fex::gpu

extern "C" {

void fex_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || width < 0 || height < 0) {
    return;
  }
  ctx->viewport[0] = x;
  ctx->viewport[1] = y;
  ctx->viewport[2] = width;
  ctx->viewport[3] = height;
  FexGpuCmdViewport pkt{};
  pkt.x = x;
  pkt.y = y;
  pkt.width = static_cast<uint32_t>(width);
  pkt.height = static_cast<uint32_t>(height);
  ctx->Enqueue(FEX_GPU_CMD_VIEWPORT, pkt);
}

void fex_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdClearColor pkt{};
  pkt.r = r;
  pkt.g = g;
  pkt.b = b;
  pkt.a = a;
  ctx->Enqueue(FEX_GPU_CMD_CLEAR_COLOR, pkt);
}

void fex_glClear(GLbitfield mask) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdClear pkt{};
  pkt.mask = mask;
  ctx->Enqueue(FEX_GPU_CMD_CLEAR, pkt);
}

GLuint fex_glCreateShader(GLenum type) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return 0;
  }
  const uint32_t id = ctx->next_shader_id++;
  ctx->shader_types[id] = type;
  return id;
}

void fex_glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string,
                        const GLint* length) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || shader == 0 || count <= 0 || !string) {
    return;
  }
  std::string combined;
  for (GLsizei i = 0; i < count; ++i) {
    if (!string[i]) {
      continue;
    }
    if (length && length[i] >= 0) {
      combined.append(string[i], static_cast<size_t>(length[i]));
    } else {
      combined.append(string[i]);
    }
  }
  if (combined.size() > std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const uint32_t off = ctx->AllocStaging(combined.data(), static_cast<uint32_t>(combined.size()));
  if (off == UINT32_MAX) {
    return;
  }
  FexGpuCmdCreateShader pkt{};
  pkt.shader_id = shader;
  pkt.shader_type = ctx->shader_types[shader];
  pkt.staging_offset = off;
  pkt.src_bytes = static_cast<uint32_t>(combined.size());
  ctx->Enqueue(FEX_GPU_CMD_CREATE_SHADER, pkt);
}

void fex_glCompileShader(GLuint shader) {
  (void)shader;
}

GLuint fex_glCreateProgram(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return 0;
  }
  const uint32_t id = ctx->next_program_id++;
  ctx->programs[id] = {};
  FexGpuCmdCreateProgram pkt{};
  pkt.program_id = id;
  ctx->Enqueue(FEX_GPU_CMD_CREATE_PROGRAM, pkt);
  return id;
}

void fex_glAttachShader(GLuint program, GLuint shader) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || program == 0 || shader == 0) {
    return;
  }
  const uint32_t type = ctx->shader_types[shader];
  if (type == GL_VERTEX_SHADER) {
    ctx->programs[program].vs_id = shader;
  } else if (type == GL_FRAGMENT_SHADER) {
    ctx->programs[program].fs_id = shader;
  }
}

void fex_glLinkProgram(GLuint program) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || program == 0) {
    return;
  }
  const auto it = ctx->programs.find(program);
  if (it == ctx->programs.end()) {
    return;
  }
  FexGpuCmdLinkProgram pkt{};
  pkt.program_id = program;
  pkt.vs_id = it->second.vs_id;
  pkt.fs_id = it->second.fs_id;
  ctx->Enqueue(FEX_GPU_CMD_LINK_PROGRAM, pkt);
}

void fex_glUseProgram(GLuint program) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  ctx->current_program = program;
  FexGpuCmdUseProgram pkt{};
  pkt.program_id = program;
  ctx->Enqueue(FEX_GPU_CMD_USE_PROGRAM, pkt);
}

void fex_glGenBuffers(GLsizei n, GLuint* buffers) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || n <= 0 || !buffers) {
    return;
  }
  for (GLsizei i = 0; i < n; ++i) {
    buffers[i] = ctx->next_buffer_id++;
  }
}

void fex_glBindBuffer(GLenum target, GLuint buffer) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  if (target == GL_ARRAY_BUFFER) {
    ctx->bound_array_buffer = buffer;
  } else if (target == GL_ELEMENT_ARRAY_BUFFER) {
    ctx->bound_element_buffer = buffer;
  }
  if (buffer != 0) {
    FexGpuCmdCreateBuffer pkt{};
    pkt.buffer_id = buffer;
    pkt.target = target;
    ctx->Enqueue(FEX_GPU_CMD_CREATE_BUFFER, pkt);
  }
}

void fex_glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || size < 0 ||
      static_cast<uint64_t>(size) > std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const uint32_t buffer_id = (target == GL_ELEMENT_ARRAY_BUFFER)
                                 ? ctx->bound_element_buffer
                                 : ctx->bound_array_buffer;
  const uint32_t data_bytes = static_cast<uint32_t>(size);
  const uint32_t off = ctx->AllocStaging(data, data_bytes);
  if (off == UINT32_MAX) {
    return;
  }
  FexGpuCmdBufferDataStaging pkt{};
  pkt.buffer_id = buffer_id;
  pkt.target = target;
  pkt.staging_offset = off;
  pkt.data_bytes = data_bytes;
  pkt.usage = usage;
  ctx->Enqueue(FEX_GPU_CMD_BUFFER_DATA_STAGING, pkt);
}

void fex_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                               GLsizei stride, const void* pointer) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  if (index < ctx->vertex_attribs.size()) {
    auto& a = ctx->vertex_attribs[index];
    a.size = size;
    a.type = type;
    a.normalized = normalized;
    a.stride = stride;
    a.guest_ptr = reinterpret_cast<uintptr_t>(pointer);
    a.buffer_id = ctx->bound_array_buffer;
  }
  if (ctx->bound_array_buffer == 0) {
    return;
  }
  FexGpuCmdVertexAttribPtr pkt{};
  pkt.index = index;
  pkt.size = size;
  pkt.type = type;
  pkt.normalized = normalized;
  pkt.stride = static_cast<uint32_t>(stride);
  pkt.offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
  pkt.buffer_id = ctx->bound_array_buffer;
  ctx->Enqueue(FEX_GPU_CMD_VERTEX_ATTRIB_PTR, pkt);
}

void fex_glGenTextures(GLsizei n, GLuint* textures) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || n <= 0 || !textures) {
    return;
  }
  for (GLsizei i = 0; i < n; ++i) {
    textures[i] = ctx->next_texture_id++;
  }
}

void fex_glBindTexture(GLenum target, GLuint texture) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  if (target == GL_TEXTURE_2D) {
    ctx->bound_texture_2d = texture;
  }
  if (texture != 0) {
    FexGpuCmdCreateTexture2D pkt{};
    pkt.texture_id = texture;
    pkt.target = target;
    ctx->Enqueue(FEX_GPU_CMD_CREATE_TEXTURE_2D, pkt);
  }
}

void fex_glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                      GLsizei height, GLint border, GLenum format, GLenum type,
                      const void* pixels) {
  (void)border;
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || width <= 0 || height <= 0) {
    return;
  }
  const uint64_t total_bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4u;
  if (total_bytes > std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const uint32_t data_bytes = static_cast<uint32_t>(total_bytes);
  const uint32_t off = pixels ? ctx->AllocStaging(pixels, data_bytes) : 0u;
  if (pixels && off == UINT32_MAX) {
    return;
  }
  FexGpuCmdTexImageStaging pkt{};
  pkt.texture_id = ctx->bound_texture_2d;
  pkt.target = target;
  pkt.level = level;
  pkt.internal_format = static_cast<uint32_t>(internalformat);
  pkt.width = static_cast<uint32_t>(width);
  pkt.height = static_cast<uint32_t>(height);
  pkt.format = format;
  pkt.type = type;
  pkt.staging_offset = off;
  pkt.data_bytes = pixels ? data_bytes : 0u;
  ctx->Enqueue(FEX_GPU_CMD_TEX_IMAGE_STAGING, pkt);
}

namespace {
size_t ClientAttribComponentBytes(GLenum type) noexcept {
  switch (type) {
    case 0x1400u: // GL_BYTE
    case 0x1401u: // GL_UNSIGNED_BYTE
      return 1u;
    case 0x1402u: // GL_SHORT
    case 0x1403u: // GL_UNSIGNED_SHORT
    case 0x140Bu: // GL_HALF_FLOAT
      return 2u;
    default:
      return 4u;
  }
}

void StageClientVertexArrays(fex::gpu::GpuContextState* ctx, GLint first, GLsizei count) {
  if (!ctx || first < 0 || count <= 0) {
    return;
  }
  const size_t num_verts = static_cast<size_t>(first) + static_cast<size_t>(count);
  for (uint32_t idx = 0; idx < ctx->vertex_attribs.size(); ++idx) {
    const auto& a = ctx->vertex_attribs[idx];
    if (!a.enabled || a.buffer_id != 0 || a.guest_ptr == 0 || a.size <= 0) {
      continue;
    }
    const size_t elem_bytes = static_cast<size_t>(a.size) * ClientAttribComponentBytes(a.type);
    const size_t eff_stride = (a.stride > 0) ? static_cast<size_t>(a.stride) : elem_bytes;
    if (eff_stride == 0) {
      continue;
    }
    constexpr size_t kMaxClientArrayBytes = 16u * 1024u * 1024u;
    if (elem_bytes > kMaxClientArrayBytes ||
        (num_verts - 1u) > (kMaxClientArrayBytes - elem_bytes) / eff_stride) {
      continue;
    }
    const size_t total_bytes = (num_verts - 1u) * eff_stride + elem_bytes;
    if (total_bytes == 0 || total_bytes > kMaxClientArrayBytes) {
      continue;
    }
    uint8_t stack_buf[4096];
    uint8_t* buf_ptr = stack_buf;
    if (total_bytes > sizeof(stack_buf)) {
      ctx->client_array_scratch.resize(total_bytes);
      buf_ptr = ctx->client_array_scratch.data();
    }
    if (!ReadClientArrayBytes(buf_ptr, a.guest_ptr, total_bytes)) {
      continue;
    }
    const uint32_t tmp_vbo = 0x80000000u + idx;
    FexGpuCmdCreateBuffer create_pkt{};
    create_pkt.buffer_id = tmp_vbo;
    create_pkt.target = GL_ARRAY_BUFFER;
    ctx->Enqueue(FEX_GPU_CMD_CREATE_BUFFER, create_pkt);

    const uint32_t off = ctx->AllocStaging(buf_ptr, static_cast<uint32_t>(total_bytes));
    if (off == UINT32_MAX) {
      continue;
    }
    FexGpuCmdBufferDataStaging data_pkt{};
    data_pkt.buffer_id = tmp_vbo;
    data_pkt.target = GL_ARRAY_BUFFER;
    data_pkt.staging_offset = off;
    data_pkt.data_bytes = static_cast<uint32_t>(total_bytes);
    data_pkt.usage = 0x88E0u; // GL_STREAM_DRAW
    ctx->Enqueue(FEX_GPU_CMD_BUFFER_DATA_STAGING, data_pkt);

    FexGpuCmdVertexAttribPtr ptr_pkt{};
    ptr_pkt.index = idx;
    ptr_pkt.size = a.size;
    ptr_pkt.type = a.type;
    ptr_pkt.normalized = a.normalized;
    ptr_pkt.stride = static_cast<uint32_t>(eff_stride);
    ptr_pkt.offset = 0u;
    ptr_pkt.buffer_id = tmp_vbo;
    ctx->Enqueue(FEX_GPU_CMD_VERTEX_ATTRIB_PTR, ptr_pkt);
  }
}
bool StageClientElementIndices(fex::gpu::GpuContextState* ctx, GLsizei count, GLenum type,
                               const void* indices, uint32_t& out_index_offset) {
  if (!ctx || count < 0) {
    return false;
  }
  if (ctx->bound_element_buffer != 0 || !indices || count == 0) {
    out_index_offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(indices));
    return true;
  }
  size_t elem_size = 0;
  switch (type) {
    case 0x1401u: // GL_UNSIGNED_BYTE
      elem_size = 1u;
      break;
    case 0x1403u: // GL_UNSIGNED_SHORT
      elem_size = 2u;
      break;
    case 0x1405u: // GL_UNSIGNED_INT
      elem_size = 4u;
      break;
    default:
      return false;
  }
  const size_t total_bytes = static_cast<size_t>(count) * elem_size;
  if (total_bytes == 0 || total_bytes > 16u * 1024u * 1024u) {
    return false;
  }
  uint8_t stack_idx[4096];
  uint8_t* idx_ptr = stack_idx;
  if (total_bytes > sizeof(stack_idx)) {
    ctx->client_index_scratch.resize(total_bytes);
    idx_ptr = ctx->client_index_scratch.data();
  }
  if (!ReadClientArrayBytes(idx_ptr, reinterpret_cast<uint64_t>(indices), total_bytes)) {
    return false;
  }
  uint32_t max_idx = 0;
  for (GLsizei i = 0; i < count; ++i) {
    uint32_t val = 0;
    if (elem_size == 1u) {
      val = idx_ptr[static_cast<size_t>(i)];
    } else if (elem_size == 2u) {
      uint16_t v16 = 0;
      std::memcpy(&v16, idx_ptr + static_cast<size_t>(i) * 2u, 2u);
      val = v16;
    } else {
      std::memcpy(&val, idx_ptr + static_cast<size_t>(i) * 4u, 4u);
    }
    if (val > max_idx) {
      max_idx = val;
    }
  }
  if (max_idx >= static_cast<uint32_t>(std::numeric_limits<GLsizei>::max())) {
    return false;
  }
  StageClientVertexArrays(ctx, 0, static_cast<GLsizei>(max_idx + 1u));

  constexpr uint32_t kSyntheticEboId = 0x80000100u;
  FexGpuCmdCreateBuffer create_pkt{};
  create_pkt.buffer_id = kSyntheticEboId;
  create_pkt.target = GL_ELEMENT_ARRAY_BUFFER;
  ctx->Enqueue(FEX_GPU_CMD_CREATE_BUFFER, create_pkt);

  const uint32_t off = ctx->AllocStaging(idx_ptr, static_cast<uint32_t>(total_bytes));
  if (off == UINT32_MAX) {
    return false;
  }
  FexGpuCmdBufferDataStaging data_pkt{};
  data_pkt.buffer_id = kSyntheticEboId;
  data_pkt.target = GL_ELEMENT_ARRAY_BUFFER;
  data_pkt.staging_offset = off;
  data_pkt.data_bytes = static_cast<uint32_t>(total_bytes);
  data_pkt.usage = 0x88E0u; // GL_STREAM_DRAW
  ctx->Enqueue(FEX_GPU_CMD_BUFFER_DATA_STAGING, data_pkt);

  out_index_offset = 0u;
  return true;
}
} // namespace

void fex_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || count < 0) {
    return;
  }
  StageClientVertexArrays(ctx, first, count);
  FexGpuCmdDrawArrays pkt{};
  pkt.mode = mode;
  pkt.first = first;
  pkt.count = static_cast<uint32_t>(count);
  ctx->Enqueue(FEX_GPU_CMD_DRAW_ARRAYS, pkt);
}

void fex_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || count < 0) {
    return;
  }
  uint32_t index_offset = 0u;
  if (!StageClientElementIndices(ctx, count, type, indices, index_offset)) {
    return;
  }
  FexGpuCmdDrawElements pkt{};
  pkt.mode = mode;
  pkt.count = static_cast<uint32_t>(count);
  pkt.index_type = type;
  pkt.index_offset = index_offset;
  ctx->Enqueue(FEX_GPU_CMD_DRAW_ELEMENTS, pkt);
}

void fex_glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || count < 0 || instancecount < 0) {
    return;
  }
  StageClientVertexArrays(ctx, first, count);
  FexGpuCmdDrawArraysInstanced pkt{};
  pkt.mode = mode;
  pkt.first = first;
  pkt.count = static_cast<uint32_t>(count);
  pkt.instance_count = static_cast<uint32_t>(instancecount);
  ctx->Enqueue(FEX_GPU_GL_CMD_DRAW_ARRAYS_INSTANCED, pkt);
}

void fex_glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void* indices,
                                 GLsizei instancecount) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || count < 0 || instancecount < 0) {
    return;
  }
  uint32_t index_offset = 0u;
  if (!StageClientElementIndices(ctx, count, type, indices, index_offset)) {
    return;
  }
  FexGpuCmdDrawElementsInstanced pkt{};
  pkt.mode = mode;
  pkt.count = static_cast<uint32_t>(count);
  pkt.index_type = type;
  pkt.index_offset = index_offset;
  pkt.instance_count = static_cast<uint32_t>(instancecount);
  ctx->Enqueue(FEX_GPU_GL_CMD_DRAW_ELEMENTS_INSTANCED, pkt);
}

void fex_glVertexAttribDivisor(GLuint index, GLuint divisor) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdVertexAttribDivisor pkt{};
  pkt.index = index;
  pkt.divisor = divisor;
  ctx->Enqueue(FEX_GPU_GL_CMD_VERTEX_ATTRIB_DIVISOR, pkt);
}

void fex_glGenerateMipmap(GLenum target) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdGenerateMipmap pkt{};
  pkt.target = target;
  ctx->Enqueue(FEX_GPU_GL_CMD_GENERATE_MIPMAP, pkt);
}

void fex_glFlush(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (ctx) {
    ctx->SubmitLocked(FEX_GPU_SUBMIT_NONE);
  }
}

void fex_glFinish(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (ctx) {
    ctx->SubmitLocked(FEX_GPU_SUBMIT_SYNC);
  }
}

void fex_glEnable(GLenum cap) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdCapState pkt{};
  pkt.cap = cap;
  ctx->Enqueue(FEX_GPU_CMD_ENABLE, pkt);
}

void fex_glDisable(GLenum cap) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdCapState pkt{};
  pkt.cap = cap;
  ctx->Enqueue(FEX_GPU_CMD_DISABLE, pkt);
}

void fex_glDepthFunc(GLenum func) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdDepthFunc pkt{};
  pkt.func = func;
  ctx->Enqueue(FEX_GPU_CMD_DEPTH_FUNC, pkt);
}

void fex_glBlendFunc(GLenum sfactor, GLenum dfactor) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdBlendFunc pkt{};
  pkt.sfactor = sfactor;
  pkt.dfactor = dfactor;
  ctx->Enqueue(FEX_GPU_CMD_BLEND_FUNC, pkt);
}

void fex_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || width < 0 || height < 0) return;
  FexGpuCmdScissor pkt{};
  pkt.x = x;
  pkt.y = y;
  pkt.width = static_cast<uint32_t>(width);
  pkt.height = static_cast<uint32_t>(height);
  ctx->Enqueue(FEX_GPU_CMD_SCISSOR, pkt);
}

GLint fex_glGetUniformLocation(GLuint program, const GLchar* name) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || program == 0 || !name || name[0] == '\0') {
    return -1;
  }
  auto& map = ctx->program_uniforms[program];
  const std::string key(name);
  auto it = map.find(key);
  if (it != map.end()) {
    return it->second;
  }
  const GLint loc = static_cast<GLint>(map.size());
  if (key.size() > std::numeric_limits<uint32_t>::max()) {
    return -1;
  }
  map.emplace(key, loc);
  const uint32_t name_bytes = static_cast<uint32_t>(key.size());
  const uint32_t off = ctx->AllocStaging(key.data(), name_bytes);
  if (off != UINT32_MAX) {
    FexGpuCmdRegisterUniform pkt{};
    pkt.program_id = program;
    pkt.location = loc;
    pkt.staging_offset = off;
    pkt.name_bytes = name_bytes;
    ctx->Enqueue(FEX_GPU_CMD_REGISTER_UNIFORM, pkt);
  }
  return loc;
}

void fex_glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || location < 0 || count <= 0 || !value) return;
  const uint64_t total_bytes =
      static_cast<uint64_t>(count) * 16u * static_cast<uint64_t>(sizeof(GLfloat));
  if (total_bytes > std::numeric_limits<uint32_t>::max()) return;
  const uint32_t bytes = static_cast<uint32_t>(total_bytes);
  const uint32_t off = ctx->AllocStaging(value, bytes);
  if (off == UINT32_MAX) return;
  FexGpuCmdUniformMat4fv pkt{};
  pkt.location = location;
  pkt.count = static_cast<uint32_t>(count);
  pkt.transpose = transpose;
  pkt.staging_offset = off;
  ctx->Enqueue(FEX_GPU_CMD_UNIFORM_MAT4FV, pkt);
}

void fex_glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || location < 0) return;
  FexGpuCmdUniform4fv pkt{};
  pkt.location = location;
  pkt.count = 1u;
  pkt.v0 = v0;
  pkt.v1 = v1;
  pkt.v2 = v2;
  pkt.v3 = v3;
  ctx->Enqueue(FEX_GPU_CMD_UNIFORM_4FV, pkt);
}

void fex_glUniform4fv(GLint location, GLsizei count, const GLfloat* value) {
  if (count <= 0 || !value) return;
  fex_glUniform4f(location, value[0], value[1], value[2], value[3]);
}

void fex_glUniform1i(GLint location, GLint v0) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || location < 0) return;
  FexGpuCmdUniform1i pkt{};
  pkt.location = location;
  pkt.v0 = v0;
  ctx->Enqueue(FEX_GPU_CMD_UNIFORM_1I, pkt);
}

void fex_glActiveTexture(GLenum texture) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdActiveTexture pkt{};
  pkt.texture_unit = texture;
  ctx->Enqueue(FEX_GPU_CMD_ACTIVE_TEXTURE, pkt);
}

void fex_glTexParameteri(GLenum target, GLenum pname, GLint param) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdTexParameteri pkt{};
  pkt.target = target;
  pkt.pname = pname;
  pkt.param = param;
  ctx->Enqueue(FEX_GPU_CMD_TEX_PARAMETERI, pkt);
}

void fex_glGenVertexArrays(GLsizei n, GLuint* arrays) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || n <= 0 || !arrays) return;
  for (GLsizei i = 0; i < n; ++i) {
    const uint32_t id = ctx->next_vao_id++;
    arrays[i] = id;
    FexGpuCmdVertexArray pkt{};
    pkt.vao_id = id;
    ctx->Enqueue(FEX_GPU_CMD_GEN_VERTEX_ARRAYS, pkt);
  }
}

void fex_glBindVertexArray(GLuint array) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  FexGpuCmdVertexArray pkt{};
  pkt.vao_id = array;
  ctx->Enqueue(FEX_GPU_CMD_BIND_VERTEX_ARRAY, pkt);
}

GLenum fex_glGetError(void) {
  return GL_NO_ERROR;
}

const GLubyte* fex_glGetString(GLenum name) {
  switch (name) {
    case GL_VENDOR:
      return reinterpret_cast<const GLubyte*>("FEX Wasm");
    case GL_RENDERER:
      return reinterpret_cast<const GLubyte*>("FEX WebGPU/WebGL2 Bridge");
    case GL_VERSION:
      return reinterpret_cast<const GLubyte*>("OpenGL ES 3.0 FEX");
    case GL_SHADING_LANGUAGE_VERSION:
      return reinterpret_cast<const GLubyte*>("OpenGL ES GLSL ES 3.00");
    default:
      return nullptr;
  }
}

void fex_glGetIntegerv(GLenum pname, GLint* data) {
  if (!data) return;
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  switch (pname) {
    case GL_MAX_TEXTURE_SIZE:
      data[0] = 8192;
      break;
    case GL_VIEWPORT:
      if (ctx) {
        data[0] = ctx->viewport[0];
        data[1] = ctx->viewport[1];
        data[2] = ctx->viewport[2];
        data[3] = ctx->viewport[3];
      } else {
        data[0] = data[1] = data[2] = data[3] = 0;
      }
      break;
    case GL_CURRENT_PROGRAM:
      data[0] = ctx ? static_cast<GLint>(ctx->current_program) : 0;
      break;
    case GL_ARRAY_BUFFER_BINDING:
      data[0] = ctx ? static_cast<GLint>(ctx->bound_array_buffer) : 0;
      break;
    case GL_TEXTURE_BINDING_2D:
      data[0] = ctx ? static_cast<GLint>(ctx->bound_texture_2d) : 0;
      break;
    default:
      data[0] = 0;
      break;
  }
}

void fex_glBindAttribLocation(GLuint program, GLuint index, const GLchar* name) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || program == 0 || !name) {
    return;
  }
  const size_t raw_len = std::strlen(name);
  if (raw_len > std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const uint32_t name_len = static_cast<uint32_t>(raw_len);
  const uint32_t off = ctx->AllocStaging(name, name_len);
  if (off == UINT32_MAX) {
    return;
  }
  FexGpuCmdBindAttribLocation pkt{};
  pkt.program = program;
  pkt.index = index;
  pkt.name_staging_offset = off;
  pkt.name_len = name_len;
  ctx->Enqueue(FEX_GPU_CMD_BIND_ATTRIB_LOCATION, pkt);
}

void fex_glEnableVertexAttribArray(GLuint index) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  if (index < ctx->vertex_attribs.size()) {
    ctx->vertex_attribs[index].enabled = true;
  }
  FexGpuCmdEnableVertexAttrib pkt{};
  pkt.index = index;
  pkt.enable = 1u;
  ctx->Enqueue(FEX_GPU_CMD_ENABLE_VERTEX_ATTRIB, pkt);
}

void fex_glDisableVertexAttribArray(GLuint index) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  if (index < ctx->vertex_attribs.size()) {
    ctx->vertex_attribs[index].enabled = false;
  }
  FexGpuCmdEnableVertexAttrib pkt{};
  pkt.index = index;
  pkt.enable = 0u;
  ctx->Enqueue(FEX_GPU_CMD_ENABLE_VERTEX_ATTRIB, pkt);
}

void fex_glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
  (void)shader;
  if (!params) {
    return;
  }
  if (pname == GL_COMPILE_STATUS) {
    *params = 1;
  } else if (pname == GL_INFO_LOG_LENGTH) {
    *params = 0;
  } else {
    *params = 0;
  }
}

void fex_glGetProgramiv(GLuint program, GLenum pname, GLint* params) {
  (void)program;
  if (!params) {
    return;
  }
  if (pname == GL_LINK_STATUS) {
    *params = 1;
  } else if (pname == GL_INFO_LOG_LENGTH) {
    *params = 0;
  } else {
    *params = 0;
  }
}

void fex_glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
  (void)shader;
  if (length) {
    *length = 0;
  }
  if (infoLog && bufSize > 0) {
    infoLog[0] = '\0';
  }
}

void fex_glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
  (void)program;
  if (length) {
    *length = 0;
  }
  if (infoLog && bufSize > 0) {
    infoLog[0] = '\0';
  }
}

void fex_glGenFramebuffers(GLsizei n, GLuint* framebuffers) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || n <= 0 || !framebuffers) {
    return;
  }
  for (GLsizei i = 0; i < n; ++i) {
    const uint32_t id = ctx->next_fbo_id++;
    framebuffers[i] = id;
    FexGpuCmdGenFramebuffers pkt{};
    pkt.fbo_id = id;
    ctx->Enqueue(FEX_GPU_CMD_GEN_FRAMEBUFFERS, pkt);
  }
}

void fex_glBindFramebuffer(GLenum target, GLuint framebuffer) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  ctx->bound_framebuffer = framebuffer;
  FexGpuCmdBindFramebuffer pkt{};
  pkt.target = target;
  pkt.fbo_id = framebuffer;
  ctx->Enqueue(FEX_GPU_CMD_BIND_FRAMEBUFFER, pkt);
}

void fex_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                GLint level) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdFramebufferTexture2D pkt{};
  pkt.target = target;
  pkt.attachment = attachment;
  pkt.textarget = textarget;
  pkt.texture_id = texture;
  pkt.level = level;
  ctx->Enqueue(FEX_GPU_CMD_FRAMEBUFFER_TEXTURE_2D, pkt);
}

GLenum fex_glCheckFramebufferStatus(GLenum target) {
  (void)target;
  return GL_FRAMEBUFFER_COMPLETE;
}

static void EmitDeleteResources(uint32_t kind, GLsizei n, const GLuint* ids) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || n <= 0 || !ids) {
    return;
  }
  for (GLsizei i = 0; i < n; ++i) {
    if (ids[i] == 0) {
      continue;
    }
    FexGpuCmdDeleteResource pkt{};
    pkt.kind = kind;
    pkt.id = ids[i];
    ctx->Enqueue(FEX_GPU_CMD_DELETE_RESOURCE, pkt);
  }
}

void fex_glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
  EmitDeleteResources(6u, n, framebuffers);
}

void fex_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                         GLsizei height, GLenum format, GLenum type, const void* pixels) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || width <= 0 || height <= 0) {
    return;
  }
  uint32_t bpp = 4u;
  if (format == 0x1907u) { // GL_RGB
    bpp = 3u;
  } else if (format == 0x1903u || format == 0x1906u || format == 0x1909u) { // GL_RED / GL_ALPHA / GL_LUMINANCE
    bpp = 1u;
  } else if (format == 0x190Au) { // GL_LUMINANCE_ALPHA
    bpp = 2u;
  }
  const uint64_t total_bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * bpp;
  if (total_bytes > std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const uint32_t data_bytes = static_cast<uint32_t>(total_bytes);
  const uint32_t off = pixels ? ctx->AllocStaging(pixels, data_bytes) : 0u;
  if (pixels && off == UINT32_MAX) {
    return;
  }
  FexGpuCmdTexSubImageStaging pkt{};
  pkt.texture_id = ctx->bound_texture_2d;
  pkt.target = target;
  pkt.level = level;
  pkt.xoffset = xoffset;
  pkt.yoffset = yoffset;
  pkt.width = static_cast<uint32_t>(width);
  pkt.height = static_cast<uint32_t>(height);
  pkt.format = format;
  pkt.tex_type = type;
  pkt.staging_offset = off;
  pkt.data_bytes = pixels ? data_bytes : 0u;
  ctx->Enqueue(FEX_GPU_CMD_TEX_SUB_IMAGE_STAGING, pkt);
}

void fex_glDeleteBuffers(GLsizei n, const GLuint* buffers) {
  EmitDeleteResources(1u, n, buffers);
}

void fex_glDeleteTextures(GLsizei n, const GLuint* textures) {
  EmitDeleteResources(2u, n, textures);
}

void fex_glDeleteShader(GLuint shader) {
  if (shader != 0) {
    if (auto* ctx = fex::gpu::GetCurrentGpuContext()) {
      ctx->shader_types.erase(shader);
    }
    EmitDeleteResources(3u, 1, &shader);
  }
}

void fex_glDeleteProgram(GLuint program) {
  if (program != 0) {
    if (auto* ctx = fex::gpu::GetCurrentGpuContext()) {
      ctx->programs.erase(program);
      ctx->program_uniforms.erase(program);
    }
    EmitDeleteResources(4u, 1, &program);
  }
}

void fex_glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
  EmitDeleteResources(5u, n, arrays);
}

void fex_glCullFace(GLenum mode) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdCullFrontFace pkt{};
  pkt.op = 1u;
  pkt.mode = mode;
  ctx->Enqueue(FEX_GPU_CMD_CULL_FRONT_FACE, pkt);
}

void fex_glFrontFace(GLenum mode) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdCullFrontFace pkt{};
  pkt.op = 2u;
  pkt.mode = mode;
  ctx->Enqueue(FEX_GPU_CMD_CULL_FRONT_FACE, pkt);
}

static void EmitUniform1f2f3f(GLint location, uint32_t count, float v0, float v1, float v2,
                              uint32_t component_count) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || location < 0 || count == 0u) {
    return;
  }
  FexGpuCmdUniform1f2f3f pkt{};
  pkt.location = location;
  pkt.count = count;
  pkt.v0 = v0;
  pkt.v1 = v1;
  pkt.v2 = v2;
  pkt.component_count = component_count;
  ctx->Enqueue(FEX_GPU_CMD_UNIFORM_1F_2F_3F, pkt);
}

void fex_glUniform1f(GLint location, GLfloat v0) {
  EmitUniform1f2f3f(location, 1u, v0, 0.0f, 0.0f, 1u);
}

void fex_glUniform2f(GLint location, GLfloat v0, GLfloat v1) {
  EmitUniform1f2f3f(location, 1u, v0, v1, 0.0f, 2u);
}

void fex_glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
  EmitUniform1f2f3f(location, 1u, v0, v1, v2, 3u);
}

void fex_glUniform3fv(GLint location, GLsizei count, const GLfloat* value) {
  if (count <= 0 || !value) {
    return;
  }
  EmitUniform1f2f3f(location, static_cast<uint32_t>(count), value[0], value[1], value[2], 3u);
}

void fex_glUniform1fv(GLint location, GLsizei count, const GLfloat* value) {
  if (count <= 0 || !value) {
    return;
  }
  EmitUniform1f2f3f(location, static_cast<uint32_t>(count), value[0], 0.0f, 0.0f, 1u);
}

SDL_GLContext fex_SDL_GL_CreateContext(SDL_Window* window) {
  (void)window;
  auto* ctx = fex::gpu::CreateGpuContext(1);
  if (ctx) {
    fex::gpu::MakeGpuContextCurrent(ctx);
  }
  return static_cast<SDL_GLContext>(ctx);
}

void fex_SDL_GL_DeleteContext(SDL_GLContext context) {
  fex::gpu::DestroyGpuContext(static_cast<fex::gpu::GpuContextState*>(context));
}

void fex_SDL_GL_SwapWindow(SDL_Window* window) {
  (void)window;
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) {
    return;
  }
  FexGpuCmdSwapBuffers pkt{};
  pkt.disp_handle = ctx->disp_handle;
  pkt.swap_interval = ctx->swap_interval;
  ctx->Enqueue(FEX_GPU_CMD_SWAP_BUFFERS, pkt);
  ctx->SubmitLocked(FEX_GPU_SUBMIT_PRESENT);
}

static std::vector<std::array<float, 16>>& ActiveMatrixStack(fex::gpu::GpuContextState* ctx) {
  return (ctx->matrix_mode == 0x1701u) ? ctx->proj_stack : ctx->mv_stack;
}

static void Mat4Mul(const float a[16], const float b[16], float out[16]) {
  float r[16]{};
  for (int col = 0; col < 4; ++col) {
    for (int row = 0; row < 4; ++row) {
      r[col * 4 + row] =
          a[0 * 4 + row] * b[col * 4 + 0] +
          a[1 * 4 + row] * b[col * 4 + 1] +
          a[2 * 4 + row] * b[col * 4 + 2] +
          a[3 * 4 + row] * b[col * 4 + 3];
    }
  }
  std::memcpy(out, r, sizeof(r));
}

static bool EnsureGL1Program(fex::gpu::GpuContextState* ctx) {
  if (ctx->gl1_program != 0) {
    return true;
  }
  static const char* kVs =
      "#version 300 es\n"
      "layout(location=0) in vec3 aPos;\n"
      "layout(location=1) in vec3 aNormal;\n"
      "uniform mat4 uProjection;\n"
      "uniform mat4 uModelView;\n"
      "uniform vec4 uLightPos;\n"
      "uniform vec4 uColor;\n"
      "out vec4 vColor;\n"
      "void main() {\n"
      "  vec4 eyePos = uModelView * vec4(aPos, 1.0);\n"
      "  vec3 n = normalize(mat3(uModelView) * aNormal);\n"
      "  vec3 l = normalize(uLightPos.xyz - eyePos.xyz * uLightPos.w);\n"
      "  float diff = max(dot(n, l), 0.0);\n"
      "  vColor = vec4(uColor.rgb * (0.2 + 0.8 * diff), uColor.a);\n"
      "  gl_Position = uProjection * eyePos;\n"
      "}\n";
  static const char* kFs =
      "#version 300 es\n"
      "precision mediump float;\n"
      "in vec4 vColor;\n"
      "out vec4 FragColor;\n"
      "void main() {\n"
      "  FragColor = vColor;\n"
      "}\n";
  const GLuint vs = fex_glCreateShader(GL_VERTEX_SHADER);
  fex_glShaderSource(vs, 1, &kVs, nullptr);
  fex_glCompileShader(vs);
  const GLuint fs = fex_glCreateShader(GL_FRAGMENT_SHADER);
  fex_glShaderSource(fs, 1, &kFs, nullptr);
  fex_glCompileShader(fs);
  const GLuint prog = fex_glCreateProgram();
  fex_glAttachShader(prog, vs);
  fex_glAttachShader(prog, fs);
  fex_glLinkProgram(prog);
  ctx->gl1_program = prog;
  ctx->gl1_loc_proj = fex_glGetUniformLocation(prog, "uProjection");
  ctx->gl1_loc_mv = fex_glGetUniformLocation(prog, "uModelView");
  ctx->gl1_loc_light = fex_glGetUniformLocation(prog, "uLightPos");
  ctx->gl1_loc_color = fex_glGetUniformLocation(prog, "uColor");
  return prog != 0;
}

static void DrawGL1Chunks(fex::gpu::GpuContextState* ctx,
                          std::vector<fex::gpu::GpuContextState::GL1Chunk>& chunks) {
  if (!EnsureGL1Program(ctx)) {
    return;
  }
  fex_glUseProgram(ctx->gl1_program);
  fex_glUniformMatrix4fv(ctx->gl1_loc_proj, 1, GL_FALSE, ctx->proj_stack.back().data());
  fex_glUniformMatrix4fv(ctx->gl1_loc_mv, 1, GL_FALSE, ctx->mv_stack.back().data());
  fex_glUniform4fv(ctx->gl1_loc_light, 1, ctx->light0_pos);
  for (auto& chunk : chunks) {
    if (chunk.verts.empty()) {
      continue;
    }
    if (chunk.vbo == 0) {
      fex_glGenBuffers(1, &chunk.vbo);
      fex_glBindBuffer(GL_ARRAY_BUFFER, chunk.vbo);
      fex_glBufferData(GL_ARRAY_BUFFER,
                       static_cast<GLsizeiptr>(chunk.verts.size() * sizeof(fex::gpu::GpuContextState::GL1Vert)),
                       chunk.verts.data(), GL_STATIC_DRAW);
    } else {
      fex_glBindBuffer(GL_ARRAY_BUFFER, chunk.vbo);
    }
    fex_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
                              static_cast<GLsizei>(sizeof(fex::gpu::GpuContextState::GL1Vert)),
                              reinterpret_cast<const void*>(0));
    fex_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE,
                              static_cast<GLsizei>(sizeof(fex::gpu::GpuContextState::GL1Vert)),
                              reinterpret_cast<const void*>(12));
    fex_glEnableVertexAttribArray(0);
    fex_glEnableVertexAttribArray(1);
    fex_glUniform4fv(ctx->gl1_loc_color, 1, chunk.rgba);
    fex_glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(chunk.verts.size()));
  }
}

static void TriangulatePrimitive(GLenum mode,
                                 const std::vector<fex::gpu::GpuContextState::GL1Vert>& in,
                                 std::vector<fex::gpu::GpuContextState::GL1Vert>& out) {
  const size_t n = in.size();
  if (mode == GL_TRIANGLES) {
    out.insert(out.end(), in.begin(), in.end());
  } else if (mode == 0x0005u) { // GL_TRIANGLE_STRIP
    for (size_t i = 2; i < n; ++i) {
      if ((i & 1u) == 0u) {
        out.push_back(in[i - 2]);
        out.push_back(in[i - 1]);
        out.push_back(in[i]);
      } else {
        out.push_back(in[i - 1]);
        out.push_back(in[i - 2]);
        out.push_back(in[i]);
      }
    }
  } else if (mode == 0x0007u) { // GL_QUADS
    for (size_t i = 0; i + 3 < n; i += 4) {
      out.push_back(in[i]);
      out.push_back(in[i + 1]);
      out.push_back(in[i + 2]);
      out.push_back(in[i]);
      out.push_back(in[i + 2]);
      out.push_back(in[i + 3]);
    }
  } else if (mode == 0x0008u) { // GL_QUAD_STRIP
    for (size_t i = 0; i + 3 < n; i += 2) {
      out.push_back(in[i]);
      out.push_back(in[i + 1]);
      out.push_back(in[i + 3]);
      out.push_back(in[i]);
      out.push_back(in[i + 3]);
      out.push_back(in[i + 2]);
    }
  } else if (mode == 0x0009u || mode == 0x0006u) { // GL_POLYGON / GL_TRIANGLE_FAN
    for (size_t i = 1; i + 1 < n; ++i) {
      out.push_back(in[0]);
      out.push_back(in[i]);
      out.push_back(in[i + 1]);
    }
  }
}

void fex_glMatrixMode(GLenum mode) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (ctx) {
    ctx->matrix_mode = mode;
  }
}

void fex_glLoadIdentity(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  auto& st = ActiveMatrixStack(ctx);
  st.back() = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

void fex_glPushMatrix(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  auto& st = ActiveMatrixStack(ctx);
  if (st.size() < 64u) {
    st.push_back(st.back());
  }
}

void fex_glPopMatrix(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  auto& st = ActiveMatrixStack(ctx);
  if (st.size() > 1u) {
    st.pop_back();
  }
}

void fex_glFrustum(double left, double right, double bottom, double top, double near_val, double far_val) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || right == left || top == bottom || far_val == near_val) return;
  const float rl = static_cast<float>(right - left);
  const float tb = static_cast<float>(top - bottom);
  const float fn = static_cast<float>(far_val - near_val);
  const float n2 = static_cast<float>(2.0 * near_val);
  const float m[16] = {
      n2 / rl, 0.0f, 0.0f, 0.0f,
      0.0f, n2 / tb, 0.0f, 0.0f,
      static_cast<float>(right + left) / rl, static_cast<float>(top + bottom) / tb,
      -static_cast<float>(far_val + near_val) / fn, -1.0f,
      0.0f, 0.0f, -static_cast<float>(2.0 * far_val * near_val) / fn, 0.0f,
  };
  auto& cur = ActiveMatrixStack(ctx).back();
  Mat4Mul(cur.data(), m, cur.data());
}

void fex_glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1};
  auto& cur = ActiveMatrixStack(ctx).back();
  Mat4Mul(cur.data(), m, cur.data());
}

void fex_glTranslated(double x, double y, double z) {
  fex_glTranslatef(static_cast<GLfloat>(x), static_cast<GLfloat>(y), static_cast<GLfloat>(z));
}

void fex_glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  const float len = std::sqrt(x * x + y * y + z * z);
  if (len <= 1e-6f) return;
  x /= len;
  y /= len;
  z /= len;
  const float rad = angle * (3.14159265358979323846f / 180.0f);
  const float c = std::cos(rad);
  const float s = std::sin(rad);
  const float ic = 1.0f - c;
  const float m[16] = {
      x * x * ic + c, y * x * ic + z * s, z * x * ic - y * s, 0.0f,
      x * y * ic - z * s, y * y * ic + c, z * y * ic + x * s, 0.0f,
      x * z * ic + y * s, y * z * ic - x * s, z * z * ic + c, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f,
  };
  auto& cur = ActiveMatrixStack(ctx).back();
  Mat4Mul(cur.data(), m, cur.data());
}

void fex_glLightfv(GLenum light, GLenum pname, const GLfloat* params) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || !params) return;
  if (light == 0x4000u && pname == 0x1203u) { // GL_LIGHT0, GL_POSITION
    std::memcpy(ctx->light0_pos, params, sizeof(ctx->light0_pos));
  }
}

void fex_glMaterialfv(GLenum face, GLenum pname, const GLfloat* params) {
  (void)face;
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || !params) return;
  if (pname == 0x1602u || pname == 0x1201u) { // GL_AMBIENT_AND_DIFFUSE / GL_DIFFUSE
    std::memcpy(ctx->material_rgba, params, sizeof(ctx->material_rgba));
  }
}

void fex_glShadeModel(GLenum mode) { (void)mode; }
void fex_glDrawBuffer(GLenum mode) { (void)mode; }

GLuint fex_glGenLists(GLsizei range) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || range <= 0) return 0u;
  if (static_cast<uint64_t>(ctx->next_list_id) + static_cast<uint64_t>(range) >
      std::numeric_limits<uint32_t>::max()) {
    return 0u;
  }
  const GLuint base = ctx->next_list_id;
  ctx->next_list_id += static_cast<uint32_t>(range);
  return base;
}

static void DestroyGL1ChunkBuffers(std::vector<fex::gpu::GpuContextState::GL1Chunk>& chunks) {
  for (auto& chunk : chunks) {
    if (chunk.vbo != 0) {
      fex_glDeleteBuffers(1, &chunk.vbo);
      chunk.vbo = 0;
    }
  }
}

void fex_glDeleteLists(GLuint list, GLsizei range) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || range <= 0) return;
  for (GLsizei i = 0; i < range; ++i) {
    auto it = ctx->display_lists.find(list + static_cast<GLuint>(i));
    if (it != ctx->display_lists.end()) {
      DestroyGL1ChunkBuffers(it->second.chunks);
      ctx->display_lists.erase(it);
    }
  }
}

void fex_glNewList(GLuint list, GLenum mode) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || list == 0) return;
  ctx->recording_list = list;
  ctx->recording_mode = mode;
  auto& chunks = ctx->display_lists[list].chunks;
  DestroyGL1ChunkBuffers(chunks);
  chunks.clear();
}

void fex_glEndList(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  const GLuint list = ctx->recording_list;
  const GLenum mode = ctx->recording_mode;
  ctx->recording_list = 0;
  ctx->recording_mode = 0;
  if (list != 0 && mode == 0x1301u) { // GL_COMPILE_AND_EXECUTE
    fex_glCallList(list);
  }
}

void fex_glCallList(GLuint list) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  auto it = ctx->display_lists.find(list);
  if (it == ctx->display_lists.end()) return;
  DrawGL1Chunks(ctx, it->second.chunks);
}

void fex_glBegin(GLenum mode) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  ctx->in_begin = true;
  ctx->begin_mode = mode;
  ctx->prim_verts.clear();
}

void fex_glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx) return;
  ctx->cur_normal[0] = nx;
  ctx->cur_normal[1] = ny;
  ctx->cur_normal[2] = nz;
}

void fex_glVertex3f(GLfloat x, GLfloat y, GLfloat z) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || !ctx->in_begin) return;
  ctx->prim_verts.push_back({x, y, z, ctx->cur_normal[0], ctx->cur_normal[1], ctx->cur_normal[2]});
}

void fex_glEnd(void) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || !ctx->in_begin) return;
  ctx->in_begin = false;
  fex::gpu::GpuContextState::GL1Chunk chunk{};
  std::memcpy(chunk.rgba, ctx->material_rgba, sizeof(chunk.rgba));
  TriangulatePrimitive(ctx->begin_mode, ctx->prim_verts, chunk.verts);
  ctx->prim_verts.clear();
  if (chunk.verts.empty()) {
    return;
  }
  if (ctx->recording_list != 0) {
    ctx->display_lists[ctx->recording_list].chunks.push_back(std::move(chunk));
  } else {
    std::vector<fex::gpu::GpuContextState::GL1Chunk> immediate(1);
    immediate[0] = std::move(chunk);
    DrawGL1Chunks(ctx, immediate);
    DestroyGL1ChunkBuffers(immediate);
  }
}

uintptr_t fex_glXCreateContext(uintptr_t dpy, uintptr_t vis, uintptr_t share_list, int direct) {
  (void)dpy;
  (void)vis;
  (void)share_list;
  (void)direct;
  return reinterpret_cast<uintptr_t>(fex::gpu::CreateGpuContext(1));
}

void fex_glXDestroyContext(uintptr_t dpy, uintptr_t ctx) {
  (void)dpy;
  fex::gpu::DestroyGpuContext(reinterpret_cast<fex::gpu::GpuContextState*>(ctx));
}

int fex_glXMakeCurrent(uintptr_t dpy, uintptr_t drawable, uintptr_t ctx) {
  (void)dpy;
  auto* gctx = reinterpret_cast<fex::gpu::GpuContextState*>(ctx);
  if (gctx && drawable != 0) {
    gctx->disp_handle = static_cast<int32_t>(drawable & 0x7FFFFFFFu);
  }
  fex::gpu::MakeGpuContextCurrent(gctx);
  return 1;
}

void fex_glXSwapBuffers(uintptr_t dpy, uintptr_t drawable) {
  (void)dpy;
  (void)drawable;
  fex_SDL_GL_SwapWindow(nullptr);
}

} // extern "C"
