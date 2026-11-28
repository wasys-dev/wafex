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
