// SPDX-License-Identifier: MIT
#include "EGLBridgeRuntime.h"
#include "GLBridgeRuntime.h"

namespace {

struct FexEglDisplay {
  EGLNativeDisplayType native_display = 0;
  bool initialized = false;
  uint32_t swap_interval = 1;
};

struct FexEglSurface {
  FexEglDisplay* dpy = nullptr;
  int32_t disp_handle = 1;
};

struct FexEglContext {
  FexEglDisplay* dpy = nullptr;
  fex::gpu::GpuContextState* gpu_ctx = nullptr;
};

} // namespace

extern "C" {

EGLDisplay fex_eglGetDisplay(EGLNativeDisplayType display_id) {
  auto* dpy = new FexEglDisplay();
  dpy->native_display = display_id;
  return static_cast<EGLDisplay>(dpy);
}

EGLBoolean fex_eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d) {
    return EGL_FALSE;
  }
  d->initialized = true;
  if (major) {
    *major = 1;
  }
  if (minor) {
    *minor = 5;
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglTerminate(EGLDisplay dpy) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d) {
    return EGL_FALSE;
  }
  delete d;
  return EGL_TRUE;
}

EGLBoolean fex_eglChooseConfig(EGLDisplay dpy, const EGLint* attrib_list, EGLConfig* configs,
                               EGLint config_size, EGLint* num_config) {
  (void)attrib_list;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d || !d->initialized) {
    return EGL_FALSE;
  }
  if (num_config) {
    *num_config = 1;
  }
  if (configs && config_size >= 1) {
    configs[0] = reinterpret_cast<EGLConfig>(uintptr_t{1});
  }
  return EGL_TRUE;
}

EGLSurface fex_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                      EGLNativeWindowType win, const EGLint* attrib_list) {
  (void)config;
  (void)attrib_list;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d || !d->initialized) {
    return EGL_NO_SURFACE;
  }
  auto* surf = new FexEglSurface();
  surf->dpy = d;
  surf->disp_handle = (win != 0) ? static_cast<int32_t>(win & 0x7FFFFFFFu) : 1;
  return static_cast<EGLSurface>(surf);
}

EGLBoolean fex_eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
  (void)dpy;
  auto* surf = static_cast<FexEglSurface*>(surface);
  delete surf;
  return EGL_TRUE;
}

EGLContext fex_eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                                const EGLint* attrib_list) {
  (void)config;
  (void)share_context;
  (void)attrib_list;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d || !d->initialized) {
    return EGL_NO_CONTEXT;
  }
  auto* ctx = new FexEglContext();
  ctx->dpy = d;
  return static_cast<EGLContext>(ctx);
}

EGLBoolean fex_eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
  (void)dpy;
  auto* c = static_cast<FexEglContext*>(ctx);
  if (c) {
    fex::gpu::DestroyGpuContext(c->gpu_ctx);
    delete c;
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
  (void)read;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  auto* surf = static_cast<FexEglSurface*>(draw);
  auto* c = static_cast<FexEglContext*>(ctx);
  if (!d) {
    return EGL_FALSE;
  }
  if (!c) {
    fex::gpu::MakeGpuContextCurrent(nullptr);
    return EGL_TRUE;
  }
  if (!c->gpu_ctx) {
    const int32_t disp_handle = surf ? surf->disp_handle : 1;
    c->gpu_ctx = fex::gpu::CreateGpuContext(disp_handle);
    if (!c->gpu_ctx) {
      return EGL_FALSE;
    }
    fex::gpu::SetGpuSwapInterval(c->gpu_ctx, d->swap_interval);
  }
  fex::gpu::MakeGpuContextCurrent(c->gpu_ctx);
  return EGL_TRUE;
}

EGLBoolean fex_eglSwapInterval(EGLDisplay dpy, EGLint interval) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d) {
    return EGL_FALSE;
  }
  d->swap_interval = (interval >= 0) ? static_cast<uint32_t>(interval) : 0u;
  if (auto* cur = fex::gpu::GetCurrentGpuContext()) {
    fex::gpu::SetGpuSwapInterval(cur, d->swap_interval);
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  auto* surf = static_cast<FexEglSurface*>(surface);
  auto* cur = fex::gpu::GetCurrentGpuContext();
  if (!d || !surf || !cur) {
    return EGL_FALSE;
  }
  fex_SDL_GL_SwapWindow(nullptr);
  return EGL_TRUE;
}

} // extern "C"
