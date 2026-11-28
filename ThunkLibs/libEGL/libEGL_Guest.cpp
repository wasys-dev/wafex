// SPDX-License-Identifier: MIT
#include "EGLBridgeRuntime.h"
#include "common/Guest.h"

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
const char* eglQueryString(EGLDisplay d, EGLint name) {
  if (!d) return nullptr;
  switch (name) {
    case EGL_VERSION: return "1.4";
    case EGL_VENDOR: return "FEX-Wasm";
    case EGL_EXTENSIONS: return "";
    case EGL_CLIENT_APIS: return "OpenGL_ES";
    default: return "";
  }
}
} // extern "C"
