// SPDX-License-Identifier: MIT
#include "GLBridgeRuntime.h"
#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#include <cstdlib>
#include <cstring>
#include <memory>

#include "thunkgen_host_libGL.inl"

namespace {
struct FreeDeleter {
  void operator()(void* p) const noexcept { std::free(p); }
};
template <typename T>
using HostBuf = std::unique_ptr<T[], FreeDeleter>;

template <typename T>
HostBuf<T> AllocHostBuf(size_t count) noexcept {
  if (count == 0) {
    return {};
  }
  return HostBuf<T>{static_cast<T*>(std::calloc(count, sizeof(T)))};
}
} // namespace

static void fexfn_impl_libGL_fex_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { ::fex_glViewport(x, y, w, h); }
static void fexfn_impl_libGL_fex_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { ::fex_glClearColor(r, g, b, a); }
static void fexfn_impl_libGL_fex_glClear(GLbitfield mask) { ::fex_glClear(mask); }
static GLuint fexfn_impl_libGL_fex_glCreateShader(GLenum type) { return ::fex_glCreateShader(type); }
static void fexfn_impl_libGL_fex_glShaderSource(GLuint s, GLsizei c, const GLchar* const* str, const GLint* len) {
  if (c <= 0 || !str) {
    return;
  }
  const size_t count = static_cast<size_t>(c);
  HostBuf<GLint> local_len;
  const GLint* len_ptr = nullptr;
  if (len) {
    local_len = AllocHostBuf<GLint>(count);
    if (!local_len ||
        !FEXWasmReadThunkArguments(local_len.get(), reinterpret_cast<uint64_t>(len),
                                   count * sizeof(GLint))) {
      return;
    }
    len_ptr = local_len.get();
  }
  auto str_bufs = std::make_unique<HostBuf<char>[]>(count);
  auto local_ptrs = AllocHostBuf<const GLchar*>(count);
  if (!str_bufs || !local_ptrs) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    uint64_t guest_str = 0;
    const uint64_t slot_addr = reinterpret_cast<uint64_t>(str) + i * sizeof(uint64_t);
    if (!FEXWasmReadThunkPointer(slot_addr, sizeof(uint64_t), &guest_str)) {
      return;
    }
    if (guest_str == 0) {
      continue;
    }
    if (len_ptr && len_ptr[i] >= 0) {
      const size_t bytes = static_cast<size_t>(len_ptr[i]);
      str_bufs[i] = AllocHostBuf<char>(bytes + 1);
      if (!str_bufs[i] ||
          (bytes > 0 && !FEXWasmReadThunkArguments(str_bufs[i].get(), guest_str, bytes))) {
        return;
      }
      local_ptrs[i] = str_bufs[i].get();
    } else {
      constexpr size_t kMaxShaderSrc = 65536;
      str_bufs[i] = AllocHostBuf<char>(kMaxShaderSrc);
      if (!str_bufs[i]) {
        return;
      }
      size_t out_len = 0;
      const auto res = FEXWasmReadThunkString(str_bufs[i].get(), guest_str, kMaxShaderSrc, &out_len);
      if (res == FEXWasmThunkStringReadResult::GuestFault) {
        return;
      }
      local_ptrs[i] = str_bufs[i].get();
    }
  }
  ::fex_glShaderSource(s, c, local_ptrs.get(), len_ptr);
}
static void fexfn_impl_libGL_fex_glCompileShader(GLuint s) { ::fex_glCompileShader(s); }
static GLuint fexfn_impl_libGL_fex_glCreateProgram(void) { return ::fex_glCreateProgram(); }
static void fexfn_impl_libGL_fex_glAttachShader(GLuint p, GLuint s) { ::fex_glAttachShader(p, s); }
static void fexfn_impl_libGL_fex_glLinkProgram(GLuint p) { ::fex_glLinkProgram(p); }
static void fexfn_impl_libGL_fex_glUseProgram(GLuint p) { ::fex_glUseProgram(p); }
static void fexfn_impl_libGL_fex_glGenBuffers(GLsizei n, GLuint* b) {
  if (n <= 0 || !b) {
    return;
  }
  auto local_ids = AllocHostBuf<GLuint>(static_cast<size_t>(n));
  if (!local_ids) {
    return;
  }
  ::fex_glGenBuffers(n, local_ids.get());
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), local_ids.get(),
                                static_cast<size_t>(n) * sizeof(GLuint));
}
static void fexfn_impl_libGL_fex_glBindBuffer(GLenum t, GLuint b) { ::fex_glBindBuffer(t, b); }
static void fexfn_impl_libGL_fex_glBufferData(GLenum t, GLsizeiptr sz, const void* d, GLenum u) {
  if (sz < 0) {
    return;
  }
  if (!d || sz == 0) {
    ::fex_glBufferData(t, sz, nullptr, u);
    return;
  }
  auto local_data = AllocHostBuf<uint8_t>(static_cast<size_t>(sz));
  if (!local_data ||
      !FEXWasmReadThunkArguments(local_data.get(), reinterpret_cast<uint64_t>(d),
                                 static_cast<size_t>(sz))) {
    return;
  }
  ::fex_glBufferData(t, sz, local_data.get(), u);
}
static void fexfn_impl_libGL_fex_glVertexAttribPointer(GLuint i, GLint sz, GLenum t, GLboolean norm, GLsizei st, const void* p) { ::fex_glVertexAttribPointer(i, sz, t, norm, st, p); }
static void fexfn_impl_libGL_fex_glGenTextures(GLsizei n, GLuint* t) {
  if (n <= 0 || !t) {
    return;
  }
  auto local_ids = AllocHostBuf<GLuint>(static_cast<size_t>(n));
  if (!local_ids) {
    return;
  }
  ::fex_glGenTextures(n, local_ids.get());
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(t), local_ids.get(),
                                static_cast<size_t>(n) * sizeof(GLuint));
}
static void fexfn_impl_libGL_fex_glBindTexture(GLenum t, GLuint tex) { ::fex_glBindTexture(t, tex); }
static void fexfn_impl_libGL_fex_glTexImage2D(GLenum t, GLint lvl, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum fmt, GLenum tp, const void* px) {
  if (w <= 0 || h <= 0) {
    return;
  }
  if (!px) {
    ::fex_glTexImage2D(t, lvl, ifmt, w, h, b, fmt, tp, nullptr);
    return;
  }
  const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  auto local_px = AllocHostBuf<uint8_t>(bytes);
  if (!local_px || !FEXWasmReadThunkArguments(local_px.get(), reinterpret_cast<uint64_t>(px), bytes)) {
    return;
  }
  ::fex_glTexImage2D(t, lvl, ifmt, w, h, b, fmt, tp, local_px.get());
}
static void fexfn_impl_libGL_fex_glDrawArrays(GLenum m, GLint f, GLsizei c) { ::fex_glDrawArrays(m, f, c); }
static void fexfn_impl_libGL_fex_glDrawElements(GLenum m, GLsizei c, GLenum t, const void* idx) { ::fex_glDrawElements(m, c, t, idx); }
static void fexfn_impl_libGL_fex_glFlush(void) { ::fex_glFlush(); }
static void fexfn_impl_libGL_fex_glFinish(void) { ::fex_glFinish(); }
static void fexfn_impl_libGL_fex_glEnable(GLenum cap) { ::fex_glEnable(cap); }
static void fexfn_impl_libGL_fex_glDisable(GLenum cap) { ::fex_glDisable(cap); }
static void fexfn_impl_libGL_fex_glDepthFunc(GLenum func) { ::fex_glDepthFunc(func); }
static void fexfn_impl_libGL_fex_glBlendFunc(GLenum s, GLenum d) { ::fex_glBlendFunc(s, d); }
static void fexfn_impl_libGL_fex_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { ::fex_glScissor(x, y, w, h); }

static GLint fexfn_impl_libGL_fex_glGetUniformLocation(GLuint program, const GLchar* name) {
  if (program == 0 || !name) {
    return -1;
  }
  constexpr size_t kMaxNameLen = 512;
  auto local_name = AllocHostBuf<char>(kMaxNameLen);
  if (!local_name) {
    return -1;
  }
  size_t out_len = 0;
  const auto res = FEXWasmReadThunkString(local_name.get(), reinterpret_cast<uint64_t>(name),
                                          kMaxNameLen, &out_len);
  if (res == FEXWasmThunkStringReadResult::GuestFault) {
    return -1;
  }
  return ::fex_glGetUniformLocation(program, local_name.get());
}

static void fexfn_impl_libGL_fex_glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* value) {
  if (loc < 0 || count <= 0 || !value) {
    return;
  }
  const size_t floats = static_cast<size_t>(count) * 16u;
  auto local_vals = AllocHostBuf<GLfloat>(floats);
  if (!local_vals ||
      !FEXWasmReadThunkArguments(local_vals.get(), reinterpret_cast<uint64_t>(value),
                                 floats * sizeof(GLfloat))) {
    return;
  }
  ::fex_glUniformMatrix4fv(loc, count, transpose, local_vals.get());
}

static void fexfn_impl_libGL_fex_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
  ::fex_glUniform4f(loc, v0, v1, v2, v3);
}

static void fexfn_impl_libGL_fex_glUniform4fv(GLint loc, GLsizei count, const GLfloat* value) {
  if (loc < 0 || count <= 0 || !value) {
    return;
  }
  const size_t floats = static_cast<size_t>(count) * 4u;
  auto local_vals = AllocHostBuf<GLfloat>(floats);
  if (!local_vals ||
      !FEXWasmReadThunkArguments(local_vals.get(), reinterpret_cast<uint64_t>(value),
                                 floats * sizeof(GLfloat))) {
    return;
  }
  ::fex_glUniform4fv(loc, count, local_vals.get());
}

static void fexfn_impl_libGL_fex_glUniform1i(GLint loc, GLint v0) {
  ::fex_glUniform1i(loc, v0);
}

static void fexfn_impl_libGL_fex_glActiveTexture(GLenum texture) {
  ::fex_glActiveTexture(texture);
}

static void fexfn_impl_libGL_fex_glTexParameteri(GLenum target, GLenum pname, GLint param) {
  ::fex_glTexParameteri(target, pname, param);
}

static void fexfn_impl_libGL_fex_glGenVertexArrays(GLsizei n, GLuint* arrays) {
  if (n <= 0 || !arrays) {
    return;
  }
  auto local_ids = AllocHostBuf<GLuint>(static_cast<size_t>(n));
  if (!local_ids) {
    return;
  }
  ::fex_glGenVertexArrays(n, local_ids.get());
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(arrays), local_ids.get(),
                                static_cast<size_t>(n) * sizeof(GLuint));
}

static void fexfn_impl_libGL_fex_glBindVertexArray(GLuint array) {
  ::fex_glBindVertexArray(array);
}

static GLenum fexfn_impl_libGL_fex_glGetError(void) {
  return ::fex_glGetError();
}

static int fexfn_impl_libGL_FEXWasmGLCopyString(GLenum name, uint64_t dst_guest_addr,
                                                uint32_t capacity) {
  if (!dst_guest_addr || capacity == 0) {
    return -1;
  }
  const char* str = reinterpret_cast<const char*>(::fex_glGetString(name));
  const size_t len = str ? std::strlen(str) : 0;
  const size_t copy_len = len < static_cast<size_t>(capacity - 1) ? len : static_cast<size_t>(capacity - 1);
  auto buf = AllocHostBuf<char>(copy_len + 1);
  if (!buf) {
    return -1;
  }
  if (copy_len > 0) {
    std::memcpy(buf.get(), str, copy_len);
  }
  buf[copy_len] = '\0';
  return FEXWasmWriteThunkResult(dst_guest_addr, buf.get(), copy_len + 1) ? static_cast<int>(copy_len) : -1;
}

static void fexfn_impl_libGL_fex_glGetIntegerv(GLenum pname, GLint* data) {
  if (!data) {
    return;
  }
  GLint vals[4] = {0, 0, 0, 0};
  ::fex_glGetIntegerv(pname, vals);
  const size_t count = (pname == GL_VIEWPORT) ? 4u : 1u;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(data), vals, count * sizeof(GLint));
}

static void fexfn_impl_libGL_fex_glBindAttribLocation(GLuint program, GLuint index, const GLchar* name) {
  if (!name) {
    return;
  }
  auto local_name = AllocHostBuf<char>(256);
  if (!local_name) {
    return;
  }
  size_t out_len = 0;
  if (FEXWasmReadThunkString(local_name.get(), reinterpret_cast<uint64_t>(name), 256, &out_len) ==
      FEXWasmThunkStringReadResult::GuestFault) {
    return;
  }
  ::fex_glBindAttribLocation(program, index, local_name.get());
}

static void fexfn_impl_libGL_fex_glEnableVertexAttribArray(GLuint index) {
  ::fex_glEnableVertexAttribArray(index);
}

static void fexfn_impl_libGL_fex_glDisableVertexAttribArray(GLuint index) {
  ::fex_glDisableVertexAttribArray(index);
}

static void fexfn_impl_libGL_fex_glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
  if (!params) {
    return;
  }
  GLint val = 0;
  ::fex_glGetShaderiv(shader, pname, &val);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(params), &val, sizeof(val));
}

static void fexfn_impl_libGL_fex_glGetProgramiv(GLuint program, GLenum pname, GLint* params) {
  if (!params) {
    return;
  }
  GLint val = 0;
  ::fex_glGetProgramiv(program, pname, &val);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(params), &val, sizeof(val));
}

extern "C" __attribute__((visibility("default"))) void* fex_gl_shared_create_context(int32_t disp_handle) {
  return fex::gpu::CreateGpuContext(disp_handle);
}

extern "C" __attribute__((visibility("default"))) void fex_gl_shared_destroy_context(void* ctx) {
  fex::gpu::DestroyGpuContext(static_cast<fex::gpu::GpuContextState*>(ctx));
}

extern "C" __attribute__((visibility("default"))) void fex_gl_shared_make_current(void* ctx) {
  fex::gpu::MakeGpuContextCurrent(static_cast<fex::gpu::GpuContextState*>(ctx));
}

extern "C" __attribute__((visibility("default"))) void* fex_gl_shared_get_current() {
  return fex::gpu::GetCurrentGpuContext();
}

extern "C" __attribute__((visibility("default"))) void fex_gl_shared_set_swap_interval(void* ctx, uint32_t interval) {
  fex::gpu::SetGpuSwapInterval(static_cast<fex::gpu::GpuContextState*>(ctx), interval);
}

extern "C" __attribute__((visibility("default"))) void fex_gl_shared_swap_window() {
  ::fex_SDL_GL_SwapWindow(nullptr);
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libGL() {
  return exports;
}
