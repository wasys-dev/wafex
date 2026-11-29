// SPDX-License-Identifier: MIT
#include "EGLBridgeRuntime.h"
#include "common/Guest.h"

#include <cstring>

#include "thunkgen_guest_libEGL.inl"

LOAD_LIB(libEGL)

extern "C" {
EGLDisplay eglGetDisplay(EGLNativeDisplayType d) { return fex_eglGetDisplay(d); }
EGLBoolean eglInitialize(EGLDisplay d, EGLint* maj, EGLint* min) { return fex_eglInitialize(d, maj, min); }
EGLBoolean eglTerminate(EGLDisplay d) { return fex_eglTerminate(d); }
EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint* a, EGLConfig* c, EGLint s, EGLint* n) { return fex_eglChooseConfig(d, a, c, s, n); }
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint* a) { return fex_eglCreateWindowSurface(d, c, w, a); }
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s) { return fex_eglDestroySurface(d, s); }
EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext sh, const EGLint* a) { return fex_eglCreateContext(d, c, sh, a); }
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) { return fex_eglDestroyContext(d, c); }
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c) { return fex_eglMakeCurrent(d, dr, rd, c); }
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint i) { return fex_eglSwapInterval(d, i); }
EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) { return fex_eglSwapBuffers(d, s); }
EGLBoolean eglBindAPI(EGLenum api) { return fex_eglBindAPI(api); }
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
      {"eglGetDisplay", reinterpret_cast<void*>(&eglGetDisplay)},
      {"eglGetPlatformDisplay", reinterpret_cast<void*>(&eglGetPlatformDisplay)},
      {"eglGetPlatformDisplayEXT", reinterpret_cast<void*>(&eglGetPlatformDisplayEXT)},
      {"eglInitialize", reinterpret_cast<void*>(&eglInitialize)},
      {"eglTerminate", reinterpret_cast<void*>(&eglTerminate)},
      {"eglChooseConfig", reinterpret_cast<void*>(&eglChooseConfig)},
      {"eglCreateWindowSurface", reinterpret_cast<void*>(&eglCreateWindowSurface)},
      {"eglCreatePlatformWindowSurface", reinterpret_cast<void*>(&eglCreatePlatformWindowSurface)},
      {"eglCreatePlatformWindowSurfaceEXT", reinterpret_cast<void*>(&eglCreatePlatformWindowSurfaceEXT)},
      {"eglDestroySurface", reinterpret_cast<void*>(&eglDestroySurface)},
      {"eglCreateContext", reinterpret_cast<void*>(&eglCreateContext)},
      {"eglDestroyContext", reinterpret_cast<void*>(&eglDestroyContext)},
      {"eglMakeCurrent", reinterpret_cast<void*>(&eglMakeCurrent)},
      {"eglSwapInterval", reinterpret_cast<void*>(&eglSwapInterval)},
      {"eglSwapBuffers", reinterpret_cast<void*>(&eglSwapBuffers)},
      {"eglBindAPI", reinterpret_cast<void*>(&eglBindAPI)},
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
