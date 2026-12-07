// SPDX-License-Identifier: MIT
#include "FEXWasm/GpuBridgeABI.h"
#include "ThunkLibs/libEGL/EGLBridgeRuntime.h"
#include "ThunkLibs/libGL/GLBridgeRuntime.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace {

struct DecodedPacket {
  uint16_t type = 0;
  uint16_t flags = 0;
  uint32_t size_bytes = 0;
  uint32_t arg0 = 0;
  uint32_t arg1 = 0;
};

struct MockGpuState {
  int32_t next_ctx = 100;
  int32_t last_disp_handle = 0;
  int create_calls = 0;
  int destroy_calls = 0;
  int submit_calls = 0;
  uint32_t last_flags = 0;
  FexGpuCmdRingHeader* ring_hdr = nullptr;
  const uint8_t* staging = nullptr;
  uint32_t staging_bytes = 0;
  std::vector<DecodedPacket> decoded;
};

int32_t MockCreate(int32_t disp_handle, uint64_t cmd_ring_ptr, uint32_t cmd_ring_bytes,
                   uint64_t staging_ptr, uint32_t staging_bytes, void* userdata) {
  (void)cmd_ring_bytes;
  auto* st = static_cast<MockGpuState*>(userdata);
  st->last_disp_handle = disp_handle;
  ++st->create_calls;
  st->ring_hdr = reinterpret_cast<FexGpuCmdRingHeader*>(static_cast<uintptr_t>(cmd_ring_ptr));
  st->staging = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(staging_ptr));
  st->staging_bytes = staging_bytes;
  return st->next_ctx++;
}

int32_t MockDestroy(int32_t ctx_handle, void* userdata) {
  (void)ctx_handle;
  auto* st = static_cast<MockGpuState*>(userdata);
  ++st->destroy_calls;
  return 0;
}

int32_t MockSubmit(int32_t ctx_handle, uint32_t write_offset, uint32_t flags, void* userdata) {
  (void)ctx_handle;
  auto* st = static_cast<MockGpuState*>(userdata);
  ++st->submit_calls;
  st->last_flags = flags;
  auto* hdr = st->ring_hdr;
  assert(hdr != nullptr);
  assert(hdr->magic == FEX_GPU_RING_MAGIC);
  assert(hdr->version == FEX_GPU_ABI_VERSION);

  const uint8_t* data = reinterpret_cast<const uint8_t*>(hdr) + hdr->data_offset;
  uint32_t r = hdr->read_offset;
  const uint32_t cap = hdr->data_bytes;

  while (r != write_offset) {
    assert(r < cap);
    assert((r % FEX_GPU_CMD_ALIGN) == 0u);
    FexGpuCmdHeader pkt{};
    std::memcpy(&pkt, data + r, sizeof(pkt));
    assert(pkt.size_bytes >= sizeof(FexGpuCmdHeader));
    assert((pkt.size_bytes % FEX_GPU_CMD_ALIGN) == 0u);
    assert(r + pkt.size_bytes <= cap);

    if (pkt.type != FEX_GPU_CMD_NOP) {
      DecodedPacket rec{};
      rec.type = pkt.type;
      rec.flags = pkt.flags;
      rec.size_bytes = pkt.size_bytes;
      if (pkt.size_bytes >= 16u) {
        std::memcpy(&rec.arg0, data + r + 8u, sizeof(uint32_t));
        std::memcpy(&rec.arg1, data + r + 12u, sizeof(uint32_t));
      }
      st->decoded.push_back(rec);
    }
    r = (r + pkt.size_bytes) % cap;
  }

  hdr->read_offset = r;
  return 0;
}

void TestBatchedDrawAndSingleSubmit() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  EGLDisplay dpy = fex_eglGetDisplay(EGL_DEFAULT_DISPLAY);
  EGLint maj = 0, min = 0;
  assert(fex_eglInitialize(dpy, &maj, &min) == EGL_TRUE && maj == 1 && min == 5);
  EGLConfig cfg = nullptr;
  EGLint ncfg = 0;
  assert(fex_eglChooseConfig(dpy, nullptr, &cfg, 1, &ncfg) == EGL_TRUE && ncfg == 1);
  EGLSurface surf = fex_eglCreateWindowSurface(dpy, cfg, 7, nullptr);
  EGLContext ctx = fex_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
  assert(fex_eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE);
  assert(mock.create_calls == 1);

  fex_glViewport(0, 0, 800, 600);
  fex_glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
  fex_glClear(GL_COLOR_BUFFER_BIT);

  const GLuint vs = fex_glCreateShader(GL_VERTEX_SHADER);
  const GLuint fs = fex_glCreateShader(GL_FRAGMENT_SHADER);
  const char* vs_src = "void main() { gl_Position = vec4(0.0); }";
  const char* fs_src = "void main() { gl_FragColor = vec4(1.0); }";
  fex_glShaderSource(vs, 1, &vs_src, nullptr);
  fex_glCompileShader(vs);
  fex_glShaderSource(fs, 1, &fs_src, nullptr);
  fex_glCompileShader(fs);

  const GLuint prog = fex_glCreateProgram();
  fex_glAttachShader(prog, vs);
  fex_glAttachShader(prog, fs);
  fex_glLinkProgram(prog);
  fex_glUseProgram(prog);

  GLuint bufs[2]{};
  fex_glGenBuffers(2, bufs);
  fex_glBindBuffer(GL_ARRAY_BUFFER, bufs[0]);
  const float verts[9] = {0.f, 0.5f, 0.f, -0.5f, -0.5f, 0.f, 0.5f, -0.5f, 0.f};
  fex_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
  fex_glVertexAttribPointer(0, 3, GL_FLOAT, 0, 12, nullptr);

  fex_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, bufs[1]);
  const uint16_t idx[3] = {0, 1, 2};
  fex_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);

  GLuint tex = 0;
  fex_glGenTextures(1, &tex);
  fex_glBindTexture(GL_TEXTURE_2D, tex);
  const uint32_t pixels[4] = {0xFF112233u, 0xFF445566u, 0xFF778899u, 0xFFAABBCCu};
  fex_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

  fex_glDrawArrays(GL_TRIANGLES, 0, 3);
  fex_glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, nullptr);

  // Zero submits before explicit flush/swap!
  assert(mock.submit_calls == 0);

  assert(fex_eglSwapBuffers(dpy, surf) == EGL_TRUE);
  assert(mock.submit_calls == 1);
  assert(mock.last_flags == FEX_GPU_SUBMIT_PRESENT);

  // Verify expected batched opcode sequence + SWAP_BUFFERS at end (18 packets).
  assert(mock.decoded.size() == 18);
  assert(mock.decoded.front().type == FEX_GPU_CMD_VIEWPORT);
  assert(mock.decoded[15].type == FEX_GPU_CMD_DRAW_ARRAYS);
  assert(mock.decoded[16].type == FEX_GPU_CMD_DRAW_ELEMENTS);
  assert(mock.decoded.back().type == FEX_GPU_CMD_SWAP_BUFFERS);
  assert(mock.decoded.back().arg0 == 7u);

  fex_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  fex_eglDestroyContext(dpy, ctx);
  fex_eglDestroySurface(dpy, surf);
  fex_eglTerminate(dpy);
  assert(mock.destroy_calls == 1);
}

void TestRingWrapAroundAndStagingBounds() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  // Use small 256B ring and 256B staging to force multiple wrap-arounds.
  auto* ctx = fex::gpu::CreateGpuContext(3, fex::gpu::GpuBridgeConfig{256u, 256u});
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  // Enqueue 30 draw calls (30 * 24B = 720B > 256B) -> triggers automatic sync flushes + wrap.
  for (int i = 0; i < 30; ++i) {
    fex_glDrawArrays(GL_TRIANGLES, i, 3);
  }
  fex_glFlush();

  int draw_count = 0;
  for (const auto& p : mock.decoded) {
    assert((p.size_bytes % FEX_GPU_CMD_ALIGN) == 0u);
    if (p.type == FEX_GPU_CMD_DRAW_ARRAYS) {
      assert(static_cast<int>(p.arg1) == draw_count);
      ++draw_count;
    }
  }
  assert(draw_count == 30);
  assert(mock.submit_calls >= 3);

  // Test staging wrap-around: upload 160B twice in a 256B staging buffer.
  const int submits_before = mock.submit_calls;
  std::vector<uint8_t> chunk(160, 0xAB);
  GLuint buf = 0;
  fex_glGenBuffers(1, &buf);
  fex_glBindBuffer(GL_ARRAY_BUFFER, buf);
  fex_glBufferData(GL_ARRAY_BUFFER, 160, chunk.data(), GL_STATIC_DRAW);
  fex_glBufferData(GL_ARRAY_BUFFER, 160, chunk.data(), GL_STATIC_DRAW);
  assert(mock.submit_calls > submits_before);

  // Oversized upload (> 256B staging) must not corrupt staging_offset.
  const uint32_t off_before = fex::gpu::GetGpuStagingOffset(ctx);
  std::vector<uint8_t> too_big(512, 0xCD);
  fex_glBufferData(GL_ARRAY_BUFFER, 512, too_big.data(), GL_STATIC_DRAW);
  assert(fex::gpu::GetGpuStagingOffset(ctx) == off_before);

  // Near-UINT32_MAX upload must not wrap AlignUp8() to 0 and corrupt staging.
  fex_glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(0xFFFFFFFCULL), too_big.data(), GL_STATIC_DRAW);
  assert(fex::gpu::GetGpuStagingOffset(ctx) == off_before);

  fex::gpu::DestroyGpuContext(ctx);
  assert(mock.destroy_calls == 1);

  // Test SDL_GL_* hookup helpers.
  SDL_GLContext sdl_ctx = fex_SDL_GL_CreateContext(nullptr);
  assert(sdl_ctx != nullptr);
  fex_glClear(GL_COLOR_BUFFER_BIT);
  const int pre_swap = mock.submit_calls;
  fex_SDL_GL_SwapWindow(nullptr);
  assert(mock.submit_calls == pre_swap + 1);
  assert(mock.last_flags == FEX_GPU_SUBMIT_PRESENT);
  fex_SDL_GL_DeleteContext(sdl_ctx);
}

void TestExpandedGLOpcodesAndQueries() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  auto* ctx = fex::gpu::CreateGpuContext(9);
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  // State & scissor commands.
  fex_glViewport(10, 20, 640, 480);
  fex_glEnable(0x0B71u);  // GL_DEPTH_TEST
  fex_glDisable(0x0BE2u); // GL_BLEND
  fex_glDepthFunc(0x0203u); // GL_LEQUAL
  fex_glBlendFunc(0x0302u, 0x0303u); // GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA
  fex_glScissor(1, 2, 300, 200);

  // Program & deterministic uniform location table.
  const GLuint prog = fex_glCreateProgram();
  assert(prog != 0u);
  fex_glUseProgram(prog);
  const GLint loc_mvp = fex_glGetUniformLocation(prog, "uMVP");
  const GLint loc_color = fex_glGetUniformLocation(prog, "uColor");
  const GLint loc_tex = fex_glGetUniformLocation(prog, "uTex");
  assert(loc_mvp >= 0 && loc_color >= 0 && loc_tex >= 0);
  assert(loc_mvp != loc_color && loc_color != loc_tex && loc_mvp != loc_tex);
  assert(fex_glGetUniformLocation(prog, "uMVP") == loc_mvp);
  assert(fex_glGetUniformLocation(prog, nullptr) == -1);
  assert(fex_glGetUniformLocation(0u, "uMVP") == -1);

  const float mat4[16] = {
      1.f, 0.f, 0.f, 0.f,
      0.f, 1.f, 0.f, 0.f,
      0.f, 0.f, 1.f, 0.f,
      0.f, 0.f, 0.f, 1.f,
  };
  const float vec4[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  fex_glUniformMatrix4fv(loc_mvp, 1, 0, mat4);
  fex_glUniform4f(loc_color, 1.0f, 0.0f, 0.5f, 1.0f);
  fex_glUniform4fv(loc_color, 1, vec4);
  fex_glUniform1i(loc_tex, 2);

  // Texture unit & sampler params + VAO.
  fex_glActiveTexture(0x84C0u); // GL_TEXTURE0
  fex_glTexParameteri(GL_TEXTURE_2D, 0x2801u, 0x2601); // GL_TEXTURE_MIN_FILTER, GL_LINEAR
  GLuint vao = 0;
  fex_glGenVertexArrays(1, &vao);
  assert(vao != 0u);
  fex_glBindVertexArray(vao);

  // Queries.
  assert(fex_glGetError() == 0u);
  assert(fex_glGetString(0x1F00u) != nullptr); // GL_VENDOR
  assert(fex_glGetString(0x1F01u) != nullptr); // GL_RENDERER
  assert(fex_glGetString(0x1F02u) != nullptr); // GL_VERSION

  GLint vp[4] = {};
  fex_glGetIntegerv(0x0BA2u, vp); // GL_VIEWPORT
  assert(vp[0] == 10 && vp[1] == 20 && vp[2] == 640 && vp[3] == 480);
  GLint cur_prog = 0;
  fex_glGetIntegerv(0x8B8Du, &cur_prog); // GL_CURRENT_PROGRAM
  assert(static_cast<GLuint>(cur_prog) == prog);

  fex_glFlush();
  assert(mock.submit_calls == 1);

  std::vector<uint16_t> opcodes;
  opcodes.reserve(mock.decoded.size());
  for (const auto& p : mock.decoded) {
    assert((p.size_bytes % FEX_GPU_CMD_ALIGN) == 0u);
    opcodes.push_back(p.type);
  }
  const std::vector<uint16_t> expected = {
      FEX_GPU_CMD_VIEWPORT,
      FEX_GPU_CMD_ENABLE,
      FEX_GPU_CMD_DISABLE,
      FEX_GPU_CMD_DEPTH_FUNC,
      FEX_GPU_CMD_BLEND_FUNC,
      FEX_GPU_CMD_SCISSOR,
      FEX_GPU_CMD_CREATE_PROGRAM,
      FEX_GPU_CMD_USE_PROGRAM,
      FEX_GPU_CMD_REGISTER_UNIFORM,
      FEX_GPU_CMD_REGISTER_UNIFORM,
      FEX_GPU_CMD_REGISTER_UNIFORM,
      FEX_GPU_CMD_UNIFORM_MAT4FV,
      FEX_GPU_CMD_UNIFORM_4FV,
      FEX_GPU_CMD_UNIFORM_4FV,
      FEX_GPU_CMD_UNIFORM_1I,
      FEX_GPU_CMD_ACTIVE_TEXTURE,
      FEX_GPU_CMD_TEX_PARAMETERI,
      FEX_GPU_CMD_GEN_VERTEX_ARRAYS,
      FEX_GPU_CMD_BIND_VERTEX_ARRAY,
  };
  assert(opcodes == expected);

  fex::gpu::DestroyGpuContext(ctx);
  assert(mock.destroy_calls == 1);
}

void TestES2GearsGLAndEGLAdditions() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  EGLDisplay dpy = fex_eglGetDisplay(EGL_DEFAULT_DISPLAY);
  assert(dpy != EGL_NO_DISPLAY);
  EGLint maj = 0, min = 0;
  assert(fex_eglInitialize(dpy, &maj, &min) == EGL_TRUE);
  assert(fex_eglBindAPI(EGL_OPENGL_ES_API) == EGL_TRUE);
  EGLConfig cfg = nullptr;
  EGLint num_cfg = 0;
  assert(fex_eglChooseConfig(dpy, nullptr, &cfg, 1, &num_cfg) == EGL_TRUE && num_cfg == 1);
  EGLint vis_id = 0, depth_sz = 0, stencil_sz = 0, cfg_id = 0, surf_type = 0, rend_type = 0;
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_NATIVE_VISUAL_ID, &vis_id) == EGL_TRUE && vis_id == 0x21);
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_DEPTH_SIZE, &depth_sz) == EGL_TRUE && depth_sz == 24);
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_STENCIL_SIZE, &stencil_sz) == EGL_TRUE && stencil_sz == 8);
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_CONFIG_ID, &cfg_id) == EGL_TRUE && cfg_id == 1);
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_SURFACE_TYPE, &surf_type) == EGL_TRUE &&
         (surf_type & EGL_WINDOW_BIT) != 0);
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_RENDERABLE_TYPE, &rend_type) == EGL_TRUE &&
         (rend_type & EGL_OPENGL_ES2_BIT) != 0);
  assert(std::strcmp(fex_eglQueryString(dpy, EGL_VERSION), "1.5") == 0);
  assert(std::strcmp(fex_eglQueryString(dpy, EGL_VENDOR), "FEX-Wasm") == 0);
  assert(std::strstr(fex_eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS),
                     "EGL_KHR_platform_wayland") != nullptr);
  assert(std::strstr(fex_eglQueryString(dpy, EGL_CLIENT_APIS), "OpenGL_ES") != nullptr);

  // Pointer-aligned EGLNativeWindowType with low 31 bits == 0 must yield non-zero disp_handle
  EGLSurface aligned_surf =
      fex_eglCreateWindowSurface(dpy, cfg, static_cast<EGLNativeWindowType>(0x100000000ull), nullptr);
  assert(aligned_surf != EGL_NO_SURFACE);
  EGLContext aligned_ctx = fex_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
  assert(aligned_ctx != EGL_NO_CONTEXT);
  EGLint surf_w = 0, surf_h = 0, ctx_ver = 0, ctx_type = 0;
  assert(fex_eglQuerySurface(dpy, aligned_surf, EGL_WIDTH, &surf_w) == EGL_TRUE && surf_w == 300);
  assert(fex_eglQuerySurface(dpy, aligned_surf, EGL_HEIGHT, &surf_h) == EGL_TRUE && surf_h == 300);
  assert(fex_eglQueryContext(dpy, aligned_ctx, EGL_CONTEXT_CLIENT_VERSION, &ctx_ver) == EGL_TRUE &&
         ctx_ver == 2);
  assert(fex_eglQueryContext(dpy, aligned_ctx, EGL_CONTEXT_CLIENT_TYPE, &ctx_type) == EGL_TRUE &&
         ctx_type == static_cast<EGLint>(EGL_OPENGL_ES_API));
  assert(fex_eglMakeCurrent(dpy, aligned_surf, aligned_surf, aligned_ctx) == EGL_TRUE);
  assert(mock.last_disp_handle == 1);
  assert(fex_eglSwapBuffers(dpy, aligned_surf) == EGL_TRUE);
  assert(fex_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) == EGL_TRUE);
  assert(fex_eglDestroyContext(dpy, aligned_ctx) == EGL_TRUE);
  assert(fex_eglDestroySurface(dpy, aligned_surf) == EGL_TRUE);

  EGLSurface surf = fex_eglCreateWindowSurface(dpy, cfg, 42, nullptr);
  EGLContext ctx = fex_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
  assert(surf != EGL_NO_SURFACE && ctx != EGL_NO_CONTEXT);
  assert(fex_eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE);

  const GLuint prog = fex_glCreateProgram();
  fex_glBindAttribLocation(prog, 0, "position");
  fex_glBindAttribLocation(prog, 1, "normal");
  fex_glEnableVertexAttribArray(0);
  fex_glEnableVertexAttribArray(1);
  fex_glDisableVertexAttribArray(1);

  GLint compiled = 0, linked = 0, log_len = -1;
  fex_glGetShaderiv(1, GL_COMPILE_STATUS, &compiled);
  fex_glGetProgramiv(prog, GL_LINK_STATUS, &linked);
  fex_glGetShaderiv(1, GL_INFO_LOG_LENGTH, &log_len);
  assert(compiled == 1 && linked == 1 && log_len == 0);

  char log_buf[16] = {'X'};
  GLsizei out_len = 99;
  fex_glGetShaderInfoLog(1, sizeof(log_buf), &out_len, log_buf);
  assert(out_len == 0 && log_buf[0] == '\0');
  fex_glGetProgramInfoLog(prog, sizeof(log_buf), &out_len, log_buf);
  assert(out_len == 0 && log_buf[0] == '\0');

  assert(fex_eglSwapBuffers(dpy, surf) == EGL_TRUE);
  assert(mock.submit_calls == 2);
  bool saw_bind_attrib = false;
  bool saw_enable_attrib = false;
  for (const auto& p : mock.decoded) {
    if (p.type == FEX_GPU_GL_CMD_BIND_ATTRIB_LOCATION) saw_bind_attrib = true;
    if (p.type == FEX_GPU_GL_CMD_ENABLE_VERTEX_ATTRIB) saw_enable_attrib = true;
  }
  assert(saw_bind_attrib && saw_enable_attrib);

  fex_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  fex_eglDestroyContext(dpy, ctx);
  fex_eglDestroySurface(dpy, surf);
  fex_eglTerminate(dpy);
}

void TestFBOAndResourceLifecycleOpcodes() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  auto* ctx = fex::gpu::CreateGpuContext(11);
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  GLuint fbo = 0;
  fex_glGenFramebuffers(1, &fbo);
  assert(fbo != 0u);
  fex_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  GLuint tex = 0;
  fex_glGenTextures(1, &tex);
  fex_glBindTexture(GL_TEXTURE_2D, tex);
  const uint8_t sub_px[2 * 2 * 4] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  fex_glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 2, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, sub_px);
  fex_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  assert(fex_glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

  fex_glCullFace(0x0405u);
  fex_glFrontFace(0x0901u);
  const float v3[3] = {1.0f, 2.0f, 3.0f};
  const float v1[1] = {0.75f};
  fex_glUniform1f(0, 0.5f);
  fex_glUniform2f(1, 1.0f, 2.0f);
  fex_glUniform3f(2, 3.0f, 4.0f, 5.0f);
  fex_glUniform3fv(3, 1, v3);
  fex_glUniform1fv(4, 1, v1);

  GLuint buf = 1, vao = 1;
  fex_glDeleteBuffers(1, &buf);
  fex_glDeleteTextures(1, &tex);
  fex_glDeleteShader(1);
  fex_glDeleteProgram(1);
  fex_glDeleteVertexArrays(1, &vao);
  fex_glDeleteFramebuffers(1, &fbo);

  fex_glFlush();
  assert(mock.submit_calls == 1);

  std::vector<uint16_t> opcodes;
  for (const auto& p : mock.decoded) {
    assert((p.size_bytes % FEX_GPU_CMD_ALIGN) == 0u);
    opcodes.push_back(p.type);
  }
  const std::vector<uint16_t> expected = {
      FEX_GPU_CMD_GEN_FRAMEBUFFERS,
      FEX_GPU_CMD_BIND_FRAMEBUFFER,
      FEX_GPU_CMD_CREATE_TEXTURE_2D,
      FEX_GPU_CMD_TEX_SUB_IMAGE_STAGING,
      FEX_GPU_CMD_FRAMEBUFFER_TEXTURE_2D,
      FEX_GPU_CMD_CULL_FRONT_FACE,
      FEX_GPU_CMD_CULL_FRONT_FACE,
      FEX_GPU_CMD_UNIFORM_1F_2F_3F,
      FEX_GPU_CMD_UNIFORM_1F_2F_3F,
      FEX_GPU_CMD_UNIFORM_1F_2F_3F,
      FEX_GPU_CMD_UNIFORM_1F_2F_3F,
      FEX_GPU_CMD_UNIFORM_1F_2F_3F,
      FEX_GPU_CMD_DELETE_RESOURCE,
      FEX_GPU_CMD_DELETE_RESOURCE,
      FEX_GPU_CMD_DELETE_RESOURCE,
      FEX_GPU_CMD_DELETE_RESOURCE,
      FEX_GPU_CMD_DELETE_RESOURCE,
      FEX_GPU_CMD_DELETE_RESOURCE,
  };
  assert(opcodes == expected);

  fex::gpu::DestroyGpuContext(ctx);
}

void TestGL1DisplayListAndMatrixPipeline() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  const uintptr_t glx_ctx = fex_glXCreateContext(1, 0x21, 0, 1);
  assert(glx_ctx != 0);
  assert(fex_glXMakeCurrent(1, 7, glx_ctx) == 1);

  const GLuint list = fex_glGenLists(1);
  assert(list != 0u);
  const float red[4] = {0.8f, 0.1f, 0.0f, 1.0f};
  const float light[4] = {5.0f, 5.0f, 10.0f, 0.0f};
  fex_glLightfv(0x4000u, 0x1203u, light);
  fex_glNewList(list, 0x1300u);
  fex_glMaterialfv(0x0404u, 0x1602u, red);
  fex_glBegin(0x0008u); // GL_QUAD_STRIP
  fex_glNormal3f(0.0f, 0.0f, 1.0f);
  fex_glVertex3f(0.0f, 0.0f, 0.0f);
  fex_glVertex3f(0.0f, 1.0f, 0.0f);
  fex_glVertex3f(1.0f, 0.0f, 0.0f);
  fex_glVertex3f(1.0f, 1.0f, 0.0f);
  fex_glEnd();
  fex_glEndList();

  fex_glMatrixMode(0x1701u); // GL_PROJECTION
  fex_glLoadIdentity();
  fex_glFrustum(-1.0, 1.0, -1.0, 1.0, 5.0, 60.0);
  fex_glMatrixMode(0x1700u); // GL_MODELVIEW
  fex_glLoadIdentity();
  fex_glPushMatrix();
  fex_glRotatef(20.0f, 0.0f, 0.0f, 1.0f);
  fex_glCallList(list);
  fex_glPopMatrix();

  fex_glXSwapBuffers(1, 7);
  assert(mock.submit_calls == 1);
  assert(mock.last_flags == FEX_GPU_SUBMIT_PRESENT);

  bool saw_shader = false, saw_buf = false, saw_uniform = false, saw_draw = false;
  for (const auto& p : mock.decoded) {
    if (p.type == FEX_GPU_CMD_CREATE_SHADER) saw_shader = true;
    if (p.type == FEX_GPU_CMD_BUFFER_DATA_STAGING) saw_buf = true;
    if (p.type == FEX_GPU_CMD_UNIFORM_MAT4FV) saw_uniform = true;
    if (p.type == FEX_GPU_CMD_DRAW_ARRAYS) {
      saw_draw = true;
      assert(p.arg1 == 0u);
    }
  }
  assert(saw_shader && saw_buf && saw_uniform && saw_draw);

  fex_glDeleteLists(list, 1);
  fex_glXDestroyContext(1, glx_ctx);
}

void TestClientSideVertexArraysOnDrawArrays() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  auto* ctx = fex::gpu::CreateGpuContext(12);
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  const float verts[6] = {-1.0f, -1.0f, 1.0f, -1.0f, 0.0f, 1.0f};
  const float colors[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
  fex_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
  fex_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, colors);
  fex_glEnableVertexAttribArray(0);
  fex_glEnableVertexAttribArray(1);
  fex_glDrawArrays(GL_TRIANGLES, 0, 3);
  fex_glFlush();

  assert(mock.submit_calls == 1);
  uint32_t create_buf_count = 0;
  uint32_t buf_data_count = 0;
  uint32_t attrib_ptr_count = 0;
  bool saw_synthetic_vbo = false;
  bool saw_draw = false;
  for (const auto& p : mock.decoded) {
    if (p.type == FEX_GPU_CMD_CREATE_BUFFER) {
      ++create_buf_count;
      if (p.arg0 >= 0x80000000u) saw_synthetic_vbo = true;
    } else if (p.type == FEX_GPU_CMD_BUFFER_DATA_STAGING) {
      ++buf_data_count;
    } else if (p.type == FEX_GPU_CMD_VERTEX_ATTRIB_PTR) {
      ++attrib_ptr_count;
    } else if (p.type == FEX_GPU_CMD_DRAW_ARRAYS) {
      saw_draw = true;
    }
  }
  assert(saw_synthetic_vbo && create_buf_count == 2 && buf_data_count == 2 &&
         attrib_ptr_count == 2 && saw_draw);

  fex::gpu::DestroyGpuContext(ctx);
}

void TestClientIndexStagingAndGLES3InstancedMipmap() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  auto* ctx = fex::gpu::CreateGpuContext(14);
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  const float verts[8] = {0.f, 0.f, 1.f, 0.f, 1.f, 1.f, 0.f, 1.f};
  const uint16_t indices[6] = {0, 1, 2, 0, 2, 3};
  fex_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
  fex_glEnableVertexAttribArray(0);
  fex_glDrawElements(GL_TRIANGLES, 6, 0x1403u /* GL_UNSIGNED_SHORT */, indices);

  fex_glVertexAttribDivisor(1, 2);
  fex_glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 4);
  fex_glDrawElementsInstanced(GL_TRIANGLES, 6, 0x1403u, indices, 5);
  fex_glGenerateMipmap(GL_TEXTURE_2D);
  fex_glFlush();

  bool saw_synthetic_ebo = false;
  bool saw_draw_elements_zero_off = false;
  bool saw_divisor = false;
  bool saw_draw_arrays_inst = false;
  bool saw_draw_elements_inst = false;
  bool saw_gen_mipmap = false;
  for (const auto& p : mock.decoded) {
    if (p.type == FEX_GPU_CMD_CREATE_BUFFER && p.arg0 == 0x80000100u) {
      saw_synthetic_ebo = true;
    } else if (p.type == FEX_GPU_CMD_DRAW_ELEMENTS && p.arg0 == GL_TRIANGLES && p.arg1 == 6u) {
      saw_draw_elements_zero_off = true;
    } else if (p.type == FEX_GPU_GL_CMD_VERTEX_ATTRIB_DIVISOR && p.arg0 == 1u && p.arg1 == 2u) {
      saw_divisor = true;
    } else if (p.type == FEX_GPU_GL_CMD_DRAW_ARRAYS_INSTANCED && p.arg0 == GL_TRIANGLES) {
      saw_draw_arrays_inst = true;
    } else if (p.type == FEX_GPU_GL_CMD_DRAW_ELEMENTS_INSTANCED && p.arg0 == GL_TRIANGLES && p.arg1 == 6u) {
      saw_draw_elements_inst = true;
    } else if (p.type == FEX_GPU_GL_CMD_GENERATE_MIPMAP && p.arg0 == GL_TEXTURE_2D) {
      saw_gen_mipmap = true;
    }
  }
  assert(saw_synthetic_ebo && saw_draw_elements_zero_off);
  assert(saw_divisor && saw_draw_arrays_inst && saw_draw_elements_inst && saw_gen_mipmap);

  fex::gpu::DestroyGpuContext(ctx);
}

std::string ReadSourceFile(const std::string& path) {
  std::ifstream in(path);
  assert(in.is_open());
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void TestOverflowAndBoundsGuards() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  auto* ctx = fex::gpu::CreateGpuContext(15);
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  const uint32_t dummy_pixel = 0xFFFFFFFFu;
  const float dummy_mat[16] = {1.f};
  const uint32_t write_before = mock.ring_hdr->write_offset;

  // 1. 65536 * 65536 * 4 overflows uint32_t; must be rejected without enqueuing.
  fex_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 65536, 65536, 0, GL_RGBA, GL_UNSIGNED_BYTE, &dummy_pixel);
  fex_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 65536, 65536, GL_RGBA, GL_UNSIGNED_BYTE, &dummy_pixel);
  assert(mock.ring_hdr->write_offset == write_before);

  // 2. Negative or >4GB buffer size must be rejected.
  fex_glBufferData(GL_ARRAY_BUFFER, -1, &dummy_pixel, GL_STATIC_DRAW);
  if constexpr (sizeof(GLsizeiptr) > 4) {
    fex_glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(1ULL << 33), &dummy_pixel, GL_STATIC_DRAW);
  }
  assert(mock.ring_hdr->write_offset == write_before);

  // 3. UniformMatrix4fv count overflow (count * 16 * 4 > UINT32_MAX) must be rejected.
  fex_glUniformMatrix4fv(0, 0x10000000, GL_FALSE, dummy_mat);
  assert(mock.ring_hdr->write_offset == write_before);

  // 4. Display list ID wraparound must return 0.
  const GLuint base1 = fex_glGenLists(0x7fffffff);
  assert(base1 != 0);
  const GLuint base2 = fex_glGenLists(0x7fffffff);
  assert(base2 != 0);
  const GLuint base3 = fex_glGenLists(0x7fffffff);
  assert(base3 == 0);

  // 5. Client-side GL_UNSIGNED_INT index == UINT32_MAX must not overflow max_idx + 1u.
  const uint32_t bad_indices[1] = {std::numeric_limits<uint32_t>::max()};
  fex_glDrawElements(GL_TRIANGLES, 1, 0x1405u /* GL_UNSIGNED_INT */, bad_indices);
  assert(mock.ring_hdr->write_offset == write_before);

  // 6. Verify libGL_Host.cpp and libGL_Guest.cpp invariants.
  std::string this_file(__FILE__);
  const size_t pos = this_file.rfind("unittests/TestGpuCommandRing.cpp");
  assert(pos != std::string::npos);
  const std::string root = this_file.substr(0, pos);
  const std::string host_src = ReadSourceFile(root + "ThunkLibs/libGL/libGL_Host.cpp");
  assert(host_src.find("std::make_unique") == std::string::npos);
  assert(host_src.find("AllocHostBufArray<char>(count)") != std::string::npos);
  assert(host_src.find("std::numeric_limits<uint32_t>::max() / 4u / static_cast<uint64_t>(h)") != std::string::npos);
  assert(host_src.find("std::numeric_limits<uint32_t>::max() / bpp / static_cast<uint64_t>(height)") != std::string::npos);
  assert(host_src.find("std::numeric_limits<uint32_t>::max() / (16u * sizeof(GLfloat))") != std::string::npos);

  const std::string guest_src = ReadSourceFile(root + "ThunkLibs/libGL/libGL_Guest.cpp");
  assert(guest_src.find("sizeof(FexXVisualInfo64)") != std::string::npos);

  fex::gpu::DestroyGpuContext(ctx);
}

void TestEGLInitializeTerminateAndCurrentContextCleanup() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  // 1. Terminating an uninitialized display returns EGL_TRUE cleanly.
  EGLDisplay uninit_dpy = fex_eglGetDisplay(EGL_DEFAULT_DISPLAY);
  assert(uninit_dpy != EGL_NO_DISPLAY);
  assert(fex_eglTerminate(uninit_dpy) == EGL_TRUE);

  // 2. fex_eglInitialize succeeds on a fresh display and on re-initialization.
  EGLDisplay dpy = fex_eglGetDisplay(EGL_DEFAULT_DISPLAY);
  EGLint maj = 0, min = 0;
  assert(fex_eglInitialize(dpy, &maj, &min) == EGL_TRUE && maj == 1 && min == 5);
  assert(fex_eglInitialize(dpy, &maj, &min) == EGL_TRUE);

  // 3. fex_eglDestroyContext on the currently bound context clears current GPU context.
  EGLConfig cfg = nullptr;
  EGLint ncfg = 0;
  assert(fex_eglChooseConfig(dpy, nullptr, &cfg, 1, &ncfg) == EGL_TRUE && ncfg == 1);
  EGLSurface surf = fex_eglCreateWindowSurface(dpy, cfg, 9, nullptr);
  EGLContext ctx = fex_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
  assert(fex_eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE);
  assert(fex::gpu::GetCurrentGpuContext() != nullptr);
  assert(fex_eglDestroyContext(dpy, ctx) == EGL_TRUE);
  assert(fex::gpu::GetCurrentGpuContext() == nullptr);
  assert(mock.destroy_calls == 1);

  assert(fex_eglDestroySurface(dpy, surf) == EGL_TRUE);
  assert(fex_eglTerminate(dpy) == EGL_TRUE);
}

void TestGL1CleanupAndShaderProgramCleanup() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  auto* ctx = fex::gpu::CreateGpuContext(16);
  assert(ctx != nullptr);
  fex::gpu::MakeGpuContextCurrent(ctx);

  // 1. Immediate mode glBegin/glEnd must delete its temporary VBO.
  fex_glBegin(GL_TRIANGLES);
  fex_glVertex3f(0.0f, 0.0f, 0.0f);
  fex_glVertex3f(1.0f, 0.0f, 0.0f);
  fex_glVertex3f(0.0f, 1.0f, 0.0f);
  fex_glEnd();
  fex_glFlush();

  bool saw_delete_vbo = false;
  for (const auto& pkt : mock.decoded) {
    if (pkt.type == FEX_GPU_CMD_DELETE_RESOURCE && pkt.arg0 == 1u && pkt.arg1 != 0u) {
      saw_delete_vbo = true;
    }
  }
  assert(saw_delete_vbo);

  // 2. Display list glDeleteLists must delete its cached VBO.
  mock.decoded.clear();
  const GLuint list = fex_glGenLists(1);
  assert(list != 0);
  fex_glNewList(list, 0x1300u /* GL_COMPILE */);
  fex_glBegin(GL_TRIANGLES);
  fex_glVertex3f(0.0f, 0.0f, 0.0f);
  fex_glVertex3f(1.0f, 0.0f, 0.0f);
  fex_glVertex3f(0.0f, 1.0f, 0.0f);
  fex_glEnd();
  fex_glEndList();
  fex_glCallList(list);
  fex_glDeleteLists(list, 1);
  fex_glFlush();

  bool saw_list_delete_vbo = false;
  for (const auto& pkt : mock.decoded) {
    if (pkt.type == FEX_GPU_CMD_DELETE_RESOURCE && pkt.arg0 == 1u && pkt.arg1 != 0u) {
      saw_list_delete_vbo = true;
    }
  }
  assert(saw_list_delete_vbo);

  // 3. Shader and program deletion emit resource deletes cleanly.
  mock.decoded.clear();
  const GLuint vs = fex_glCreateShader(GL_VERTEX_SHADER);
  const GLuint prog = fex_glCreateProgram();
  fex_glAttachShader(prog, vs);
  fex_glDeleteShader(vs);
  fex_glDeleteProgram(prog);
  fex_glFlush();

  bool saw_del_shader = false;
  bool saw_del_prog = false;
  for (const auto& pkt : mock.decoded) {
    if (pkt.type == FEX_GPU_CMD_DELETE_RESOURCE) {
      if (pkt.arg0 == 3u && pkt.arg1 == vs) saw_del_shader = true;
      if (pkt.arg0 == 4u && pkt.arg1 == prog) saw_del_prog = true;
    }
  }
  assert(saw_del_shader && saw_del_prog);

  fex::gpu::DestroyGpuContext(ctx);
}

void TestEglQueryAndSwapEdgeCases() {
  fex::gpu::ResetGpuBridgeForTesting();
  MockGpuState mock{};
  FexGpuHostDispatch dispatch{
      .context_create = &MockCreate,
      .context_destroy = &MockDestroy,
      .submit = &MockSubmit,
      .userdata = &mock,
  };
  fex_gpu_set_host_dispatch(&dispatch);

  EGLDisplay dpy = fex_eglGetDisplay(EGL_DEFAULT_DISPLAY);
  assert(dpy != EGL_NO_DISPLAY);
  EGLint val = 0;
  assert(fex_eglChooseConfig(dpy, nullptr, nullptr, 0, &val) == EGL_FALSE);
  assert(fex_eglInitialize(dpy, nullptr, nullptr) == EGL_TRUE);
  assert(fex_eglBindAPI(EGL_OPENGL_ES_API) == EGL_TRUE);
  assert(fex_eglBindAPI(0x9999u) == EGL_FALSE);

  EGLConfig cfg = nullptr;
  EGLint ncfg = 0;
  assert(fex_eglChooseConfig(dpy, nullptr, &cfg, 1, &ncfg) == EGL_TRUE && ncfg == 1);
  assert(fex_eglGetConfigAttrib(dpy, cfg, EGL_BUFFER_SIZE, &val) == EGL_TRUE && val == 32);

  EGLSurface pix = fex_eglCreatePixmapSurface(dpy, cfg, 0x1234u, nullptr);
  assert(pix != EGL_NO_SURFACE);
  assert(fex_eglQuerySurface(dpy, pix, EGL_WIDTH, &val) == EGL_TRUE && val == 300);
  assert(fex_eglQuerySurface(dpy, pix, EGL_HEIGHT, &val) == EGL_TRUE && val == 300);
  assert(fex_eglSwapBuffers(dpy, pix) == EGL_FALSE);

  EGLContext ctx = fex_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
  assert(ctx != EGL_NO_CONTEXT);
  assert(fex_eglQueryContext(dpy, ctx, EGL_CONTEXT_CLIENT_VERSION, &val) == EGL_TRUE && val == 2);
  assert(fex_eglMakeCurrent(dpy, pix, pix, ctx) == EGL_TRUE);
  assert(fex_eglSwapBuffers(dpy, pix) == EGL_TRUE);

  assert(fex_eglDestroyContext(dpy, ctx) == EGL_TRUE);
  assert(fex_eglDestroySurface(dpy, pix) == EGL_TRUE);
  assert(fex_eglTerminate(dpy) == EGL_TRUE);
}

} // namespace

int main() {
  TestBatchedDrawAndSingleSubmit();
  TestRingWrapAroundAndStagingBounds();
  TestExpandedGLOpcodesAndQueries();
  TestES2GearsGLAndEGLAdditions();
  TestFBOAndResourceLifecycleOpcodes();
  TestGL1DisplayListAndMatrixPipeline();
  TestClientSideVertexArraysOnDrawArrays();
  TestClientIndexStagingAndGLES3InstancedMipmap();
  TestOverflowAndBoundsGuards();
  TestEGLInitializeTerminateAndCurrentContextCleanup();
  TestGL1CleanupAndShaderProgramCleanup();
  TestEglQueryAndSwapEdgeCases();
  return 0;
}
