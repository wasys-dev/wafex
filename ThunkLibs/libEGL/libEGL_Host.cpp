// SPDX-License-Identifier: MIT
#include "EGLBridgeRuntime.h"
#include "common/Host.h"
#include "Tools/LinuxEmulation/ThunkArguments.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>

#include "thunkgen_host_libEGL.inl"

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

static EGLDisplay fexfn_impl_libEGL_fex_eglGetDisplay(EGLNativeDisplayType d) { return ::fex_eglGetDisplay(d); }
static EGLBoolean fexfn_impl_libEGL_fex_eglInitialize(EGLDisplay d, EGLint* maj, EGLint* min) {
  EGLint local_maj = 0;
  EGLint local_min = 0;
  const EGLBoolean ok = ::fex_eglInitialize(d, maj ? &local_maj : nullptr, min ? &local_min : nullptr);
  if (ok == EGL_TRUE) {
    if (maj && !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(maj), &local_maj, sizeof(local_maj))) {
      return EGL_FALSE;
    }
    if (min && !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(min), &local_min, sizeof(local_min))) {
      return EGL_FALSE;
    }
  }
  return ok;
}
static EGLBoolean fexfn_impl_libEGL_fex_eglTerminate(EGLDisplay d) { return ::fex_eglTerminate(d); }
static EGLBoolean fexfn_impl_libEGL_fex_eglChooseConfig(EGLDisplay d, const EGLint* a, EGLConfig* c, EGLint s, EGLint* n) {
  if (c && s < 0) {
    return EGL_FALSE;
  }
  EGLConfig stack_configs[16] = {};
  HostBuf<EGLConfig> heap_configs;
  EGLConfig* cfg_ptr = nullptr;
  if (c && s > 0) {
    if (s <= 16) {
      cfg_ptr = stack_configs;
    } else {
      if (static_cast<size_t>(s) > std::numeric_limits<size_t>::max() / sizeof(EGLConfig)) {
        return EGL_FALSE;
      }
      heap_configs = AllocHostBuf<EGLConfig>(static_cast<size_t>(s));
      if (!heap_configs) {
        return EGL_FALSE;
      }
      cfg_ptr = heap_configs.get();
    }
  }
  EGLint local_n = 0;
  const EGLBoolean ok = ::fex_eglChooseConfig(
      d, a, cfg_ptr, s, n ? &local_n : nullptr);
  if (ok == EGL_TRUE) {
    if (n && !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(n), &local_n, sizeof(local_n))) {
      return EGL_FALSE;
    }
    if (c && s > 0 && local_n > 0) {
      const EGLint copy_count = std::min(s, local_n);
      if (!Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(c), cfg_ptr,
                                   static_cast<size_t>(copy_count) * sizeof(EGLConfig))) {
        return EGL_FALSE;
      }
    }
  }
  return ok;
}
static EGLSurface fexfn_impl_libEGL_fex_eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint* a) { return ::fex_eglCreateWindowSurface(d, c, w, a); }
static EGLBoolean fexfn_impl_libEGL_fex_eglDestroySurface(EGLDisplay d, EGLSurface s) { return ::fex_eglDestroySurface(d, s); }
static EGLContext fexfn_impl_libEGL_fex_eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext sh, const EGLint* a) { return ::fex_eglCreateContext(d, c, sh, a); }
static EGLBoolean fexfn_impl_libEGL_fex_eglDestroyContext(EGLDisplay d, EGLContext c) { return ::fex_eglDestroyContext(d, c); }
static EGLBoolean fexfn_impl_libEGL_fex_eglMakeCurrent(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c) { return ::fex_eglMakeCurrent(d, dr, rd, c); }
static EGLBoolean fexfn_impl_libEGL_fex_eglSwapInterval(EGLDisplay d, EGLint i) { return ::fex_eglSwapInterval(d, i); }
static EGLBoolean fexfn_impl_libEGL_fex_eglSwapBuffers(EGLDisplay d, EGLSurface s) { return ::fex_eglSwapBuffers(d, s); }
static EGLBoolean fexfn_impl_libEGL_fex_eglBindAPI(EGLenum api) { return ::fex_eglBindAPI(api); }
static EGLSurface fexfn_impl_libEGL_fex_eglCreatePixmapSurface(EGLDisplay d, EGLConfig c, uintptr_t p, const EGLint* a) {
  return ::fex_eglCreatePixmapSurface(d, c, p, a);
}
static EGLBoolean fexfn_impl_libEGL_fex_eglGetConfigAttrib(EGLDisplay d, EGLConfig c, EGLint attr, EGLint* val) {
  EGLint local_val = 0;
  const EGLBoolean ok = ::fex_eglGetConfigAttrib(d, c, attr, val ? &local_val : nullptr);
  if (ok == EGL_TRUE && val &&
      !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(val), &local_val, sizeof(local_val))) {
    return EGL_FALSE;
  }
  return ok;
}
static EGLBoolean fexfn_impl_libEGL_fex_eglQuerySurface(EGLDisplay d, EGLSurface s, EGLint attr, EGLint* val) {
  EGLint local_val = 0;
  const EGLBoolean ok = ::fex_eglQuerySurface(d, s, attr, val ? &local_val : nullptr);
  if (ok == EGL_TRUE && val &&
      !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(val), &local_val, sizeof(local_val))) {
    return EGL_FALSE;
  }
  return ok;
}
static EGLBoolean fexfn_impl_libEGL_fex_eglQueryContext(EGLDisplay d, EGLContext c, EGLint attr, EGLint* val) {
  EGLint local_val = 0;
  const EGLBoolean ok = ::fex_eglQueryContext(d, c, attr, val ? &local_val : nullptr);
  if (ok == EGL_TRUE && val &&
      !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(val), &local_val, sizeof(local_val))) {
    return EGL_FALSE;
  }
  return ok;
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libEGL() {
  return exports;
}
