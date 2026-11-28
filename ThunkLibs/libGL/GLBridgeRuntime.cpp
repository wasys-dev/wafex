// SPDX-License-Identifier: MIT
#include "GLBridgeRuntime.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

std::mutex g_gpu_mutex;
fex::gpu::GpuContextState* g_current_ctx = nullptr;

#if !defined(__wasm__)
FexGpuHostDispatch g_gpu_host_dispatch{};
#endif

constexpr uint32_t AlignUp8(uint32_t v) noexcept {
  return (v + 7u) & ~7u;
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
  static int32_t next_ctx = 1;
  return next_ctx++;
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
  uint32_t bound_array_buffer = 0;
  uint32_t bound_element_buffer = 0;
  uint32_t bound_texture_2d = 0;
  uint32_t bound_framebuffer = 0;
  uint32_t current_program = 0;
  int32_t viewport[4] = {0, 0, 0, 0};

  std::unordered_map<uint32_t, uint32_t> shader_types;
  std::unordered_map<uint32_t, ProgramAttachments> programs;
  std::unordered_map<uint32_t, std::unordered_map<std::string, GLint>> program_uniforms;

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

void ResetGpuBridgeForTesting() noexcept {
  std::lock_guard<std::mutex> lock(g_gpu_mutex);
  g_current_ctx = nullptr;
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
  if (!ctx || size < 0) {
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
  const uint32_t data_bytes = static_cast<uint32_t>(width) * static_cast<uint32_t>(height) * 4u;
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

void fex_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
  auto* ctx = fex::gpu::GetCurrentGpuContext();
  if (!ctx || count < 0) {
    return;
  }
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
  FexGpuCmdDrawElements pkt{};
  pkt.mode = mode;
  pkt.count = static_cast<uint32_t>(count);
  pkt.index_type = type;
  pkt.index_offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(indices));
  ctx->Enqueue(FEX_GPU_CMD_DRAW_ELEMENTS, pkt);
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
  const uint32_t bytes = static_cast<uint32_t>(count) * 16u * static_cast<uint32_t>(sizeof(GLfloat));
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
  const uint32_t name_len = static_cast<uint32_t>(std::strlen(name));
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
  const uint32_t data_bytes = static_cast<uint32_t>(width) * static_cast<uint32_t>(height) * bpp;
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
    EmitDeleteResources(3u, 1, &shader);
  }
}

void fex_glDeleteProgram(GLuint program) {
  if (program != 0) {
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

} // extern "C"
