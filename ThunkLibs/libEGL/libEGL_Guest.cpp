// SPDX-License-Identifier: MIT
#include "EGLBridgeRuntime.h"
#include "common/Guest.h"

#include <cstring>

#include "thunkgen_guest_libEGL.inl"

LOAD_LIB(libEGL)

namespace {

constexpr EGLint kEglSuccess = 0x3000;
constexpr EGLint kEglDraw = 0x3059;
constexpr EGLint kEglRead = 0x305A;

thread_local EGLenum g_current_api = EGL_OPENGL_ES_API;
thread_local EGLDisplay g_current_display = EGL_NO_DISPLAY;
thread_local EGLSurface g_current_draw_surface = EGL_NO_SURFACE;
thread_local EGLSurface g_current_read_surface = EGL_NO_SURFACE;
thread_local EGLContext g_current_context = EGL_NO_CONTEXT;

} // namespace

extern "C" {
EGLint eglGetError() { return kEglSuccess; }
EGLDisplay eglGetDisplay(EGLNativeDisplayType d) { return fex_eglGetDisplay(d); }
EGLBoolean eglInitialize(EGLDisplay d, EGLint* maj, EGLint* min) { return fex_eglInitialize(d, maj, min); }
EGLBoolean eglTerminate(EGLDisplay d) {
  if (d && d == g_current_display) {
    g_current_display = EGL_NO_DISPLAY;
    g_current_draw_surface = EGL_NO_SURFACE;
    g_current_read_surface = EGL_NO_SURFACE;
    g_current_context = EGL_NO_CONTEXT;
  }
  return fex_eglTerminate(d);
}
EGLBoolean eglGetConfigs(EGLDisplay d, EGLConfig* c, EGLint s, EGLint* n) {
  return fex_eglChooseConfig(d, nullptr, c, s, n);
}
EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint* a, EGLConfig* c, EGLint s, EGLint* n) { return fex_eglChooseConfig(d, a, c, s, n); }
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint* a) { return fex_eglCreateWindowSurface(d, c, w, a); }
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s) {
  if (s && s == g_current_draw_surface) g_current_draw_surface = EGL_NO_SURFACE;
  if (s && s == g_current_read_surface) g_current_read_surface = EGL_NO_SURFACE;
  return fex_eglDestroySurface(d, s);
}
EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext sh, const EGLint* a) { return fex_eglCreateContext(d, c, sh, a); }
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) {
  if (c && c == g_current_context) g_current_context = EGL_NO_CONTEXT;
  return fex_eglDestroyContext(d, c);
}
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c) {
  const EGLBoolean ok = fex_eglMakeCurrent(d, dr, rd, c);
  if (ok) {
    if (c == EGL_NO_CONTEXT) {
      g_current_display = EGL_NO_DISPLAY;
      g_current_draw_surface = EGL_NO_SURFACE;
      g_current_read_surface = EGL_NO_SURFACE;
      g_current_context = EGL_NO_CONTEXT;
    } else {
      g_current_display = d;
      g_current_draw_surface = dr;
      g_current_read_surface = rd;
      g_current_context = c;
    }
  }
  return ok;
}
EGLDisplay eglGetCurrentDisplay() { return g_current_display; }
EGLContext eglGetCurrentContext() { return g_current_context; }
EGLSurface eglGetCurrentSurface(EGLint readdraw) {
  if (readdraw == kEglDraw) return g_current_draw_surface;
  if (readdraw == kEglRead) return g_current_read_surface;
  return EGL_NO_SURFACE;
}
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint i) { return fex_eglSwapInterval(d, i); }
EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) { return fex_eglSwapBuffers(d, s); }
EGLBoolean eglBindAPI(EGLenum api) {
  const EGLBoolean ok = fex_eglBindAPI(api);
  if (ok) {
    g_current_api = api;
  }
  return ok;
}
EGLenum eglQueryAPI() { return g_current_api; }
EGLBoolean eglWaitClient() { return EGL_TRUE; }
EGLBoolean eglWaitGL() { return EGL_TRUE; }
EGLBoolean eglWaitNative(EGLint engine) {
  (void)engine;
  return EGL_TRUE;
}
EGLBoolean eglReleaseThread() {
  if (g_current_display != EGL_NO_DISPLAY && g_current_context != EGL_NO_CONTEXT) {
    (void)fex_eglMakeCurrent(g_current_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  }
  g_current_display = EGL_NO_DISPLAY;
  g_current_draw_surface = EGL_NO_SURFACE;
  g_current_read_surface = EGL_NO_SURFACE;
  g_current_context = EGL_NO_CONTEXT;
  g_current_api = EGL_OPENGL_ES_API;
  return EGL_TRUE;
}
EGLSurface eglCreatePixmapSurface(EGLDisplay d, EGLConfig c, uintptr_t p, const EGLint* a) {
  return fex_eglCreatePixmapSurface(d, c, p, a);
}
EGLBoolean eglGetConfigAttrib(EGLDisplay d, EGLConfig c, EGLint attr, EGLint* val) {
  return fex_eglGetConfigAttrib(d, c, attr, val);
}
EGLBoolean eglQuerySurface(EGLDisplay d, EGLSurface s, EGLint attr, EGLint* val) {
  return fex_eglQuerySurface(d, s, attr, val);
}
EGLBoolean eglQueryContext(EGLDisplay d, EGLContext c, EGLint attr, EGLint* val) {
  return fex_eglQueryContext(d, c, attr, val);
}
const char* eglQueryString(EGLDisplay d, EGLint name) {
  if (name == EGL_EXTENSIONS) {
    return "EGL_KHR_surfaceless_context EGL_EXT_platform_wayland EGL_KHR_platform_wayland "
           "EGL_EXT_platform_x11 EGL_KHR_get_all_proc_addresses";
  }
  if (!d) return nullptr;
  switch (name) {
    case EGL_VERSION: return "1.5";
    case EGL_VENDOR: return "FEX-Wasm";
    case EGL_CLIENT_APIS: return "OpenGL_ES OpenGL";
    default: return "";
  }
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void* native_display,
                                 const EGLint* attrib_list) {
  (void)platform;
  (void)attrib_list;
  return fex_eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(native_display));
}

EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void* native_display,
                                    const EGLint* attrib_list) {
  return eglGetPlatformDisplay(platform, native_display, attrib_list);
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay d, EGLConfig c, void* native_window,
                                          const EGLint* attrib_list) {
  return fex_eglCreateWindowSurface(d, c, reinterpret_cast<EGLNativeWindowType>(native_window),
                                    attrib_list);
}

EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay d, EGLConfig c, void* native_window,
                                             const EGLint* attrib_list) {
  return eglCreatePlatformWindowSurface(d, c, native_window, attrib_list);
}

void* eglGetProcAddress(const char* procname) {
  if (!procname) {
    return nullptr;
  }
  struct Entry {
    const char* name;
    void* fn;
  };
  const Entry table[] = {
      {"eglGetError", reinterpret_cast<void*>(&eglGetError)},
      {"eglGetDisplay", reinterpret_cast<void*>(&eglGetDisplay)},
      {"eglGetPlatformDisplay", reinterpret_cast<void*>(&eglGetPlatformDisplay)},
      {"eglGetPlatformDisplayEXT", reinterpret_cast<void*>(&eglGetPlatformDisplayEXT)},
      {"eglInitialize", reinterpret_cast<void*>(&eglInitialize)},
      {"eglTerminate", reinterpret_cast<void*>(&eglTerminate)},
      {"eglGetConfigs", reinterpret_cast<void*>(&eglGetConfigs)},
      {"eglChooseConfig", reinterpret_cast<void*>(&eglChooseConfig)},
      {"eglCreateWindowSurface", reinterpret_cast<void*>(&eglCreateWindowSurface)},
      {"eglCreatePlatformWindowSurface", reinterpret_cast<void*>(&eglCreatePlatformWindowSurface)},
      {"eglCreatePlatformWindowSurfaceEXT", reinterpret_cast<void*>(&eglCreatePlatformWindowSurfaceEXT)},
      {"eglDestroySurface", reinterpret_cast<void*>(&eglDestroySurface)},
      {"eglCreateContext", reinterpret_cast<void*>(&eglCreateContext)},
      {"eglDestroyContext", reinterpret_cast<void*>(&eglDestroyContext)},
      {"eglMakeCurrent", reinterpret_cast<void*>(&eglMakeCurrent)},
      {"eglGetCurrentDisplay", reinterpret_cast<void*>(&eglGetCurrentDisplay)},
      {"eglGetCurrentContext", reinterpret_cast<void*>(&eglGetCurrentContext)},
      {"eglGetCurrentSurface", reinterpret_cast<void*>(&eglGetCurrentSurface)},
      {"eglSwapInterval", reinterpret_cast<void*>(&eglSwapInterval)},
      {"eglSwapBuffers", reinterpret_cast<void*>(&eglSwapBuffers)},
      {"eglBindAPI", reinterpret_cast<void*>(&eglBindAPI)},
      {"eglQueryAPI", reinterpret_cast<void*>(&eglQueryAPI)},
      {"eglWaitClient", reinterpret_cast<void*>(&eglWaitClient)},
      {"eglWaitGL", reinterpret_cast<void*>(&eglWaitGL)},
      {"eglWaitNative", reinterpret_cast<void*>(&eglWaitNative)},
      {"eglReleaseThread", reinterpret_cast<void*>(&eglReleaseThread)},
      {"eglCreatePixmapSurface", reinterpret_cast<void*>(&eglCreatePixmapSurface)},
      {"eglGetConfigAttrib", reinterpret_cast<void*>(&eglGetConfigAttrib)},
      {"eglQuerySurface", reinterpret_cast<void*>(&eglQuerySurface)},
      {"eglQueryContext", reinterpret_cast<void*>(&eglQueryContext)},
      {"eglQueryString", reinterpret_cast<void*>(&eglQueryString)},
      {"eglGetProcAddress", reinterpret_cast<void*>(&eglGetProcAddress)},
  };
  for (const auto& entry : table) {
    if (std::strcmp(procname, entry.name) == 0) {
      return entry.fn;
    }
  }
  return nullptr;
}
} // extern "C"
