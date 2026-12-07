// SPDX-License-Identifier: MIT
#include "EGLBridgeRuntime.h"
#include "GLBridgeRuntime.h"

#if defined(__wasm__)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#endif

namespace {

#if defined(__wasm__)
struct SharedGLBridge {
  void* (*create_context)(int32_t) = nullptr;
  void (*destroy_context)(void*) = nullptr;
  void (*make_current)(void*) = nullptr;
  void* (*get_current)() = nullptr;
  void (*set_swap_interval)(void*, uint32_t) = nullptr;
  void (*swap_window)() = nullptr;
  bool resolved = false;
  bool available = false;
  std::mutex mutex;

  bool EnsureResolved() noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    if (resolved) {
      return available;
    }
    resolved = true;

    auto try_open = [&](const char* candidate) -> void* {
      if (!candidate || candidate[0] == '\0') {
        return nullptr;
      }
      return ::dlopen(candidate, RTLD_LOCAL | RTLD_NOW);
    };

    void* handle = nullptr;
    if (const char* env_dir = std::getenv("FEX_THUNKHOSTLIBS")) {
      size_t len = std::strlen(env_dir);
      while (len > 0 && env_dir[len - 1] == '/') {
        --len;
      }
      if (len > 0 && len + 16 < 512) {
        char path[512];
        std::snprintf(path, sizeof(path), "%.*s/libGL-host.so", static_cast<int>(len), env_dir);
        handle = try_open(path);
      }
    }
    if (!handle) {
      handle = try_open("/usr/local/lib/fex-emu/HostThunks/libGL-host.so");
    }
    if (!handle) {
      handle = try_open("/usr/lib/fex-emu/HostThunks/libGL-host.so");
    }
    if (!handle) {
      handle = try_open("libGL-host.so");
    }
    if (!handle) {
      return false;
    }

    create_context = reinterpret_cast<void* (*)(int32_t)>(::dlsym(handle, "fex_gl_shared_create_context"));
    destroy_context = reinterpret_cast<void (*)(void*)>(::dlsym(handle, "fex_gl_shared_destroy_context"));
    make_current = reinterpret_cast<void (*)(void*)>(::dlsym(handle, "fex_gl_shared_make_current"));
    get_current = reinterpret_cast<void* (*)()>(::dlsym(handle, "fex_gl_shared_get_current"));
    set_swap_interval = reinterpret_cast<void (*)(void*, uint32_t)>(::dlsym(handle, "fex_gl_shared_set_swap_interval"));
    swap_window = reinterpret_cast<void (*)()>(::dlsym(handle, "fex_gl_shared_swap_window"));
    available = create_context && destroy_context && make_current && get_current && set_swap_interval && swap_window;
    return available;
  }
};

SharedGLBridge g_shared_gl;

void* BridgeCreateContext(int32_t disp_handle) {
  return g_shared_gl.EnsureResolved() ? g_shared_gl.create_context(disp_handle) : nullptr;
}

void BridgeDestroyContext(void* ctx) {
  if (ctx && g_shared_gl.EnsureResolved()) {
    g_shared_gl.destroy_context(ctx);
  }
}

void BridgeMakeCurrent(void* ctx) {
  if (g_shared_gl.EnsureResolved()) {
    g_shared_gl.make_current(ctx);
  }
}

void* BridgeGetCurrent() {
  return g_shared_gl.EnsureResolved() ? g_shared_gl.get_current() : nullptr;
}

void BridgeSetSwapInterval(void* ctx, uint32_t interval) {
  if (g_shared_gl.EnsureResolved()) {
    g_shared_gl.set_swap_interval(ctx, interval);
  }
}

void BridgeSwapWindow() {
  if (g_shared_gl.EnsureResolved()) {
    g_shared_gl.swap_window();
  }
}
#else
void* BridgeCreateContext(int32_t disp_handle) {
  return fex::gpu::CreateGpuContext(disp_handle);
}

void BridgeDestroyContext(void* ctx) {
  fex::gpu::DestroyGpuContext(static_cast<fex::gpu::GpuContextState*>(ctx));
}

void BridgeMakeCurrent(void* ctx) {
  fex::gpu::MakeGpuContextCurrent(static_cast<fex::gpu::GpuContextState*>(ctx));
}

void* BridgeGetCurrent() {
  return fex::gpu::GetCurrentGpuContext();
}

void BridgeSetSwapInterval(void* ctx, uint32_t interval) {
  fex::gpu::SetGpuSwapInterval(static_cast<fex::gpu::GpuContextState*>(ctx), interval);
}

void BridgeSwapWindow() {
  fex_SDL_GL_SwapWindow(nullptr);
}
#endif

struct FexEglDisplay {
  EGLNativeDisplayType native_display = 0;
  bool initialized = false;
  uint32_t swap_interval = 1;
};

struct FexEglSurface {
  FexEglDisplay* dpy = nullptr;
  int32_t disp_handle = 1;
  int32_t width = 300;
  int32_t height = 300;
};

struct FexEglContext {
  FexEglDisplay* dpy = nullptr;
  void* gpu_ctx = nullptr;
  EGLint client_version = 2;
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
  if (!d || !d->initialized || (configs && config_size < 0)) {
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
  const int32_t masked = static_cast<int32_t>(win & 0x7FFFFFFFu);
  surf->disp_handle = (win != 0 && masked > 0) ? masked : 1;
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
    if (c->gpu_ctx && c->gpu_ctx == BridgeGetCurrent()) {
      BridgeMakeCurrent(nullptr);
    }
    BridgeDestroyContext(c->gpu_ctx);
    delete c;
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
  (void)read;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  auto* surf = static_cast<FexEglSurface*>(draw);
  auto* c = static_cast<FexEglContext*>(ctx);
  if (!d || !d->initialized) {
    return EGL_FALSE;
  }
  if (!c) {
    BridgeMakeCurrent(nullptr);
    return EGL_TRUE;
  }
  if (!c->gpu_ctx) {
    const int32_t disp_handle = surf ? surf->disp_handle : 1;
    c->gpu_ctx = BridgeCreateContext(disp_handle);
    if (!c->gpu_ctx) {
      return EGL_FALSE;
    }
    BridgeSetSwapInterval(c->gpu_ctx, d->swap_interval);
  }
  BridgeMakeCurrent(c->gpu_ctx);
  return EGL_TRUE;
}

EGLBoolean fex_eglSwapInterval(EGLDisplay dpy, EGLint interval) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d || !d->initialized) {
    return EGL_FALSE;
  }
  d->swap_interval = (interval >= 0) ? static_cast<uint32_t>(interval) : 0u;
  if (auto* cur = BridgeGetCurrent()) {
    BridgeSetSwapInterval(cur, d->swap_interval);
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  auto* surf = static_cast<FexEglSurface*>(surface);
  auto* cur = BridgeGetCurrent();
  if (!d || !d->initialized || !surf || !cur) {
    return EGL_FALSE;
  }
  BridgeSwapWindow();
  return EGL_TRUE;
}

EGLBoolean fex_eglBindAPI(EGLenum api) {
  constexpr EGLenum kEglOpenGLApi = 0x30A2u;
  if (api != EGL_OPENGL_ES_API && api != kEglOpenGLApi) {
    return EGL_FALSE;
  }
  return EGL_TRUE;
}

EGLSurface fex_eglCreatePixmapSurface(EGLDisplay dpy, EGLConfig config,
                                      uintptr_t pixmap, const EGLint* attrib_list) {
  (void)config;
  (void)attrib_list;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d || !d->initialized) {
    return EGL_NO_SURFACE;
  }
  auto* surf = new FexEglSurface();
  surf->dpy = d;
  const int32_t masked = static_cast<int32_t>(pixmap & 0x7FFFFFFFu);
  surf->disp_handle = (pixmap != 0 && masked > 0) ? masked : 1;
  return static_cast<EGLSurface>(surf);
}

EGLBoolean fex_eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config,
                                  EGLint attribute, EGLint* value) {
  (void)config;
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d || !d->initialized || !value) {
    return EGL_FALSE;
  }
  switch (attribute) {
    case EGL_NATIVE_VISUAL_ID:
      *value = 0x21;
      break;
    case EGL_RED_SIZE:
    case EGL_GREEN_SIZE:
    case EGL_BLUE_SIZE:
    case EGL_ALPHA_SIZE:
      *value = 8;
      break;
    case EGL_DEPTH_SIZE:
      *value = 24;
      break;
    case EGL_STENCIL_SIZE:
      *value = 8;
      break;
    case EGL_CONFIG_ID:
      *value = 1;
      break;
    case EGL_BUFFER_SIZE:
      *value = 32;
      break;
    case EGL_SURFACE_TYPE:
      *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT;
      break;
    case EGL_RENDERABLE_TYPE:
      *value = EGL_OPENGL_ES2_BIT | EGL_OPENGL_BIT;
      break;
    default:
      *value = 0;
      break;
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglQuerySurface(EGLDisplay dpy, EGLSurface surface,
                               EGLint attribute, EGLint* value) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  auto* surf = static_cast<FexEglSurface*>(surface);
  if (!d || !d->initialized || !surf || !value) {
    return EGL_FALSE;
  }
  switch (attribute) {
    case EGL_WIDTH:
      *value = surf->width;
      break;
    case EGL_HEIGHT:
      *value = surf->height;
      break;
    case EGL_CONFIG_ID:
      *value = 1;
      break;
    case EGL_RENDER_BUFFER:
      *value = EGL_BACK_BUFFER;
      break;
    default:
      *value = 0;
      break;
  }
  return EGL_TRUE;
}

EGLBoolean fex_eglQueryContext(EGLDisplay dpy, EGLContext ctx,
                               EGLint attribute, EGLint* value) {
  auto* d = static_cast<FexEglDisplay*>(dpy);
  auto* c = static_cast<FexEglContext*>(ctx);
  if (!d || !d->initialized || !c || !value) {
    return EGL_FALSE;
  }
  switch (attribute) {
    case EGL_CONFIG_ID:
      *value = 1;
      break;
    case EGL_CONTEXT_CLIENT_TYPE:
      *value = static_cast<EGLint>(EGL_OPENGL_ES_API);
      break;
    case EGL_CONTEXT_CLIENT_VERSION:
      *value = c->client_version;
      break;
    case EGL_RENDER_BUFFER:
      *value = EGL_BACK_BUFFER;
      break;
    default:
      *value = 0;
      break;
  }
  return EGL_TRUE;
}

const char* fex_eglQueryString(EGLDisplay dpy, EGLint name) {
  if (name == EGL_EXTENSIONS) {
    return "EGL_KHR_surfaceless_context EGL_EXT_platform_wayland EGL_KHR_platform_wayland "
           "EGL_EXT_platform_x11 EGL_KHR_get_all_proc_addresses";
  }
  auto* d = static_cast<FexEglDisplay*>(dpy);
  if (!d) {
    return nullptr;
  }
  switch (name) {
    case EGL_VERSION:
      return "1.5";
    case EGL_VENDOR:
      return "FEX-Wasm";
    case EGL_CLIENT_APIS:
      return "OpenGL_ES OpenGL";
    default:
      return "";
  }
}

} // extern "C"
