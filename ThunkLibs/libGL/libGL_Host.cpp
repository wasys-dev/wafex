// SPDX-License-Identifier: MIT
#include "GLBridgeRuntime.h"
#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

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

template <typename T>
struct HostBufArray {
  HostBuf<T>* ptr = nullptr;
  size_t count = 0;
  HostBufArray() noexcept = default;
  HostBufArray(const HostBufArray&) = delete;
  HostBufArray& operator=(const HostBufArray&) = delete;
  HostBufArray(HostBufArray&& o) noexcept : ptr(o.ptr), count(o.count) {
    o.ptr = nullptr;
    o.count = 0;
  }
  HostBufArray& operator=(HostBufArray&& o) noexcept {
    if (this != &o) {
      reset();
      ptr = o.ptr;
      count = o.count;
      o.ptr = nullptr;
      o.count = 0;
    }
    return *this;
  }
  ~HostBufArray() { reset(); }
  void reset() noexcept {
    if (ptr) {
      for (size_t i = 0; i < count; ++i) {
        ptr[i].~HostBuf<T>();
      }
      std::free(ptr);
      ptr = nullptr;
      count = 0;
    }
  }
  explicit operator bool() const noexcept { return ptr != nullptr; }
  HostBuf<T>& operator[](size_t i) noexcept { return ptr[i]; }
};

template <typename T>
HostBufArray<T> AllocHostBufArray(size_t count) noexcept {
  HostBufArray<T> arr;
  if (count == 0 || count > (std::numeric_limits<size_t>::max() / sizeof(HostBuf<T>))) {
    return arr;
  }
  auto* raw = static_cast<HostBuf<T>*>(std::calloc(count, sizeof(HostBuf<T>)));
  if (!raw) {
    return arr;
  }
  for (size_t i = 0; i < count; ++i) {
    new (raw + i) HostBuf<T>();
  }
  arr.ptr = raw;
  arr.count = count;
  return arr;
}

bool ReadGuestClientArray(void* dst, uint64_t guest_addr, size_t bytes) {
  return FEXWasmReadThunkArguments(dst, guest_addr, bytes);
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
  if (count > std::numeric_limits<size_t>::max() / sizeof(uint64_t)) {
    return;
  }
  const uint64_t str_base = reinterpret_cast<uint64_t>(str);
  if (str_base > std::numeric_limits<uint64_t>::max() - count * sizeof(uint64_t)) {
    return;
  }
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
  auto str_bufs = AllocHostBufArray<char>(count);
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
  if (n <= 0 || !b ||
      static_cast<uint64_t>(n) > std::numeric_limits<uint32_t>::max() / sizeof(GLuint)) {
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
  if (n <= 0 || !t ||
      static_cast<uint64_t>(n) > std::numeric_limits<uint32_t>::max() / sizeof(GLuint)) {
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
  if (static_cast<uint64_t>(w) > std::numeric_limits<uint32_t>::max() / 4u / static_cast<uint64_t>(h)) {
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
static void fexfn_impl_libGL_fex_glDrawArrays(GLenum m, GLint f, GLsizei c) {
  fex::gpu::SetClientArrayReader(&ReadGuestClientArray);
  ::fex_glDrawArrays(m, f, c);
}
static void fexfn_impl_libGL_fex_glDrawElements(GLenum m, GLsizei c, GLenum t, const void* idx) {
  fex::gpu::SetClientArrayReader(&ReadGuestClientArray);
  ::fex_glDrawElements(m, c, t, idx);
}
static void fexfn_impl_libGL_fex_glDrawArraysInstanced(GLenum m, GLint f, GLsizei c, GLsizei ic) {
  fex::gpu::SetClientArrayReader(&ReadGuestClientArray);
  ::fex_glDrawArraysInstanced(m, f, c, ic);
}
static void fexfn_impl_libGL_fex_glDrawElementsInstanced(GLenum m, GLsizei c, GLenum t, const void* idx, GLsizei ic) {
  fex::gpu::SetClientArrayReader(&ReadGuestClientArray);
  ::fex_glDrawElementsInstanced(m, c, t, idx, ic);
}
static void fexfn_impl_libGL_fex_glVertexAttribDivisor(GLuint idx, GLuint div) {
  ::fex_glVertexAttribDivisor(idx, div);
}
static void fexfn_impl_libGL_fex_glGenerateMipmap(GLenum target) {
  ::fex_glGenerateMipmap(target);
}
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
  char local_name[512] = {};
  size_t out_len = 0;
  const auto res = FEXWasmReadThunkString(local_name, reinterpret_cast<uint64_t>(name),
                                          sizeof(local_name), &out_len);
  if (res == FEXWasmThunkStringReadResult::GuestFault) {
    return -1;
  }
  return ::fex_glGetUniformLocation(program, local_name);
}

static void fexfn_impl_libGL_fex_glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* value) {
  if (loc < 0 || count <= 0 || !value) {
    return;
  }
  if (static_cast<uint64_t>(count) > std::numeric_limits<uint32_t>::max() / (16u * sizeof(GLfloat))) {
    return;
  }
  const size_t floats = static_cast<size_t>(count) * 16u;
  GLfloat stack_vals[16];
  HostBuf<GLfloat> heap_vals;
  GLfloat* ptr = stack_vals;
  if (floats > 16u) {
    heap_vals = AllocHostBuf<GLfloat>(floats);
    if (!heap_vals) {
      return;
    }
    ptr = heap_vals.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(value), floats * sizeof(GLfloat))) {
    return;
  }
  ::fex_glUniformMatrix4fv(loc, count, transpose, ptr);
}

static void fexfn_impl_libGL_fex_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
  ::fex_glUniform4f(loc, v0, v1, v2, v3);
}

static void fexfn_impl_libGL_fex_glUniform4fv(GLint loc, GLsizei count, const GLfloat* value) {
  if (loc < 0 || count <= 0 || !value) {
    return;
  }
  if (static_cast<uint64_t>(count) > std::numeric_limits<uint32_t>::max() / (4u * sizeof(GLfloat))) {
    return;
  }
  const size_t floats = static_cast<size_t>(count) * 4u;
  GLfloat stack_vals[16];
  HostBuf<GLfloat> heap_vals;
  GLfloat* ptr = stack_vals;
  if (floats > 16u) {
    heap_vals = AllocHostBuf<GLfloat>(floats);
    if (!heap_vals) {
      return;
    }
    ptr = heap_vals.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(value), floats * sizeof(GLfloat))) {
    return;
  }
  ::fex_glUniform4fv(loc, count, ptr);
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
  if (n <= 0 || !arrays ||
      static_cast<uint64_t>(n) > std::numeric_limits<uint32_t>::max() / sizeof(GLuint)) {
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
  char local_name[256] = {};
  size_t out_len = 0;
  if (FEXWasmReadThunkString(local_name, reinterpret_cast<uint64_t>(name), sizeof(local_name), &out_len) ==
      FEXWasmThunkStringReadResult::GuestFault) {
    return;
  }
  ::fex_glBindAttribLocation(program, index, local_name);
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

static void fexfn_impl_libGL_fex_glGenFramebuffers(GLsizei n, GLuint* framebuffers) {
  if (n <= 0 || !framebuffers ||
      static_cast<uint64_t>(n) > std::numeric_limits<uint32_t>::max() / sizeof(GLuint)) {
    return;
  }
  auto buf = AllocHostBuf<GLuint>(static_cast<size_t>(n));
  if (!buf) {
    return;
  }
  ::fex_glGenFramebuffers(n, buf.get());
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(framebuffers), buf.get(),
                                static_cast<size_t>(n) * sizeof(GLuint));
}

static void fexfn_impl_libGL_fex_glBindFramebuffer(GLenum target, GLuint framebuffer) {
  ::fex_glBindFramebuffer(target, framebuffer);
}

static void fexfn_impl_libGL_fex_glFramebufferTexture2D(GLenum target, GLenum attachment,
                                                        GLenum textarget, GLuint texture,
                                                        GLint level) {
  ::fex_glFramebufferTexture2D(target, attachment, textarget, texture, level);
}

static GLenum fexfn_impl_libGL_fex_glCheckFramebufferStatus(GLenum target) {
  return ::fex_glCheckFramebufferStatus(target);
}

static void DeleteResourceIds(void (*fn)(GLsizei, const GLuint*), GLsizei n, const GLuint* ids) {
  if (n <= 0 || !ids ||
      static_cast<uint64_t>(n) > std::numeric_limits<uint32_t>::max() / sizeof(GLuint)) {
    return;
  }
  auto buf = AllocHostBuf<GLuint>(static_cast<size_t>(n));
  if (!buf || !FEXWasmReadThunkArguments(buf.get(), reinterpret_cast<uint64_t>(ids),
                                         static_cast<size_t>(n) * sizeof(GLuint))) {
    return;
  }
  fn(n, buf.get());
}

static void fexfn_impl_libGL_fex_glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
  DeleteResourceIds(&::fex_glDeleteFramebuffers, n, framebuffers);
}

static void fexfn_impl_libGL_fex_glTexSubImage2D(GLenum target, GLint level, GLint xoffset,
                                                 GLint yoffset, GLsizei width, GLsizei height,
                                                 GLenum format, GLenum type, const void* pixels) {
  if (width <= 0 || height <= 0) {
    return;
  }
  uint32_t bpp = 4u;
  if (format == 0x1907u) {
    bpp = 3u;
  } else if (format == 0x1903u || format == 0x1906u || format == 0x1909u) {
    bpp = 1u;
  } else if (format == 0x190Au) {
    bpp = 2u;
  }
  if (static_cast<uint64_t>(width) > std::numeric_limits<uint32_t>::max() / bpp / static_cast<uint64_t>(height)) {
    return;
  }
  const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * bpp;
  if (!pixels) {
    ::fex_glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, nullptr);
    return;
  }
  auto buf = AllocHostBuf<uint8_t>(bytes);
  if (!buf || !FEXWasmReadThunkArguments(buf.get(), reinterpret_cast<uint64_t>(pixels), bytes)) {
    return;
  }
  ::fex_glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, buf.get());
}

static void fexfn_impl_libGL_fex_glDeleteBuffers(GLsizei n, const GLuint* buffers) {
  DeleteResourceIds(&::fex_glDeleteBuffers, n, buffers);
}

static void fexfn_impl_libGL_fex_glDeleteTextures(GLsizei n, const GLuint* textures) {
  DeleteResourceIds(&::fex_glDeleteTextures, n, textures);
}

static void fexfn_impl_libGL_fex_glDeleteShader(GLuint shader) {
  ::fex_glDeleteShader(shader);
}

static void fexfn_impl_libGL_fex_glDeleteProgram(GLuint program) {
  ::fex_glDeleteProgram(program);
}

static void fexfn_impl_libGL_fex_glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
  DeleteResourceIds(&::fex_glDeleteVertexArrays, n, arrays);
}

static void fexfn_impl_libGL_fex_glCullFace(GLenum mode) {
  ::fex_glCullFace(mode);
}

static void fexfn_impl_libGL_fex_glFrontFace(GLenum mode) {
  ::fex_glFrontFace(mode);
}

static void fexfn_impl_libGL_fex_glUniform1f(GLint location, GLfloat v0) {
  ::fex_glUniform1f(location, v0);
}

static void fexfn_impl_libGL_fex_glUniform2f(GLint location, GLfloat v0, GLfloat v1) {
  ::fex_glUniform2f(location, v0, v1);
}

static void fexfn_impl_libGL_fex_glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
  ::fex_glUniform3f(location, v0, v1, v2);
}

static void fexfn_impl_libGL_fex_glUniform3fv(GLint location, GLsizei count, const GLfloat* value) {
  if (location < 0 || count <= 0 || !value) {
    return;
  }
  if (static_cast<uint64_t>(count) > std::numeric_limits<uint32_t>::max() / (3u * sizeof(GLfloat))) {
    return;
  }
  const size_t floats = static_cast<size_t>(count) * 3u;
  GLfloat stack_vals[16];
  HostBuf<GLfloat> heap_vals;
  GLfloat* ptr = stack_vals;
  if (floats > 16u) {
    heap_vals = AllocHostBuf<GLfloat>(floats);
    if (!heap_vals) {
      return;
    }
    ptr = heap_vals.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(value), floats * sizeof(GLfloat))) {
    return;
  }
  ::fex_glUniform3fv(location, count, ptr);
}

static void fexfn_impl_libGL_fex_glUniform1fv(GLint location, GLsizei count, const GLfloat* value) {
  if (location < 0 || count <= 0 || !value ||
      static_cast<uint64_t>(count) > std::numeric_limits<uint32_t>::max() / sizeof(GLfloat)) {
    return;
  }
  const size_t floats = static_cast<size_t>(count);
  GLfloat stack_vals[16];
  HostBuf<GLfloat> heap_vals;
  GLfloat* ptr = stack_vals;
  if (floats > 16u) {
    heap_vals = AllocHostBuf<GLfloat>(floats);
    if (!heap_vals) {
      return;
    }
    ptr = heap_vals.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(value), floats * sizeof(GLfloat))) {
    return;
  }
  ::fex_glUniform1fv(location, count, ptr);
}

static void fexfn_impl_libGL_fex_glMatrixMode(GLenum mode) { ::fex_glMatrixMode(mode); }
static void fexfn_impl_libGL_fex_glLoadIdentity(void) { ::fex_glLoadIdentity(); }
static void fexfn_impl_libGL_fex_glPushMatrix(void) { ::fex_glPushMatrix(); }
static void fexfn_impl_libGL_fex_glPopMatrix(void) { ::fex_glPopMatrix(); }
static void fexfn_impl_libGL_fex_glFrustum(double left, double right, double bottom, double top,
                                           double near_val, double far_val) {
  ::fex_glFrustum(left, right, bottom, top, near_val, far_val);
}
static void fexfn_impl_libGL_fex_glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
  ::fex_glTranslatef(x, y, z);
}
static void fexfn_impl_libGL_fex_glTranslated(double x, double y, double z) {
  ::fex_glTranslated(x, y, z);
}
static void fexfn_impl_libGL_fex_glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
  ::fex_glRotatef(angle, x, y, z);
}
static void fexfn_impl_libGL_fex_glLightfv(GLenum light, GLenum pname, const GLfloat* params) {
  if (!params) return;
  GLfloat buf[4] = {};
  if (!FEXWasmReadThunkArguments(buf, reinterpret_cast<uint64_t>(params), sizeof(buf))) return;
  ::fex_glLightfv(light, pname, buf);
}
static void fexfn_impl_libGL_fex_glMaterialfv(GLenum face, GLenum pname, const GLfloat* params) {
  if (!params) return;
  GLfloat buf[4] = {};
  if (!FEXWasmReadThunkArguments(buf, reinterpret_cast<uint64_t>(params), sizeof(buf))) return;
  ::fex_glMaterialfv(face, pname, buf);
}
static void fexfn_impl_libGL_fex_glShadeModel(GLenum mode) { ::fex_glShadeModel(mode); }
static void fexfn_impl_libGL_fex_glDrawBuffer(GLenum mode) { ::fex_glDrawBuffer(mode); }
static GLuint fexfn_impl_libGL_fex_glGenLists(GLsizei range) { return ::fex_glGenLists(range); }
static void fexfn_impl_libGL_fex_glDeleteLists(GLuint list, GLsizei range) {
  ::fex_glDeleteLists(list, range);
}
static void fexfn_impl_libGL_fex_glNewList(GLuint list, GLenum mode) { ::fex_glNewList(list, mode); }
static void fexfn_impl_libGL_fex_glEndList(void) { ::fex_glEndList(); }
static void fexfn_impl_libGL_fex_glCallList(GLuint list) { ::fex_glCallList(list); }
static void fexfn_impl_libGL_fex_glBegin(GLenum mode) { ::fex_glBegin(mode); }
static void fexfn_impl_libGL_fex_glEnd(void) { ::fex_glEnd(); }
static void fexfn_impl_libGL_fex_glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz) {
  ::fex_glNormal3f(nx, ny, nz);
}
static void fexfn_impl_libGL_fex_glVertex3f(GLfloat x, GLfloat y, GLfloat z) {
  ::fex_glVertex3f(x, y, z);
}
static uintptr_t fexfn_impl_libGL_fex_glXCreateContext(uintptr_t dpy, uintptr_t vis,
                                                        uintptr_t share_list, int direct) {
  return ::fex_glXCreateContext(dpy, vis, share_list, direct);
}
static void fexfn_impl_libGL_fex_glXDestroyContext(uintptr_t dpy, uintptr_t ctx) {
  ::fex_glXDestroyContext(dpy, ctx);
}
static int fexfn_impl_libGL_fex_glXMakeCurrent(uintptr_t dpy, uintptr_t drawable, uintptr_t ctx) {
  return ::fex_glXMakeCurrent(dpy, drawable, ctx);
}
static void fexfn_impl_libGL_fex_glXSwapBuffers(uintptr_t dpy, uintptr_t drawable) {
  ::fex_glXSwapBuffers(dpy, drawable);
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
