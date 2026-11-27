// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

extern "C" {

typedef void* EGLDisplay;
typedef void* EGLConfig;
typedef void* EGLSurface;
typedef void* EGLContext;
typedef uintptr_t EGLNativeDisplayType;
typedef uintptr_t EGLNativeWindowType;
typedef unsigned int EGLBoolean;
typedef int32_t EGLint;

#define EGL_FALSE 0u
#define EGL_TRUE 1u
#define EGL_DEFAULT_DISPLAY ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NONE 0x3038

EGLDisplay fex_eglGetDisplay(EGLNativeDisplayType display_id);
EGLBoolean fex_eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor);
EGLBoolean fex_eglTerminate(EGLDisplay dpy);
EGLBoolean fex_eglChooseConfig(EGLDisplay dpy, const EGLint* attrib_list, EGLConfig* configs,
                               EGLint config_size, EGLint* num_config);
EGLSurface fex_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                      EGLNativeWindowType win, const EGLint* attrib_list);
EGLBoolean fex_eglDestroySurface(EGLDisplay dpy, EGLSurface surface);
EGLContext fex_eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                                const EGLint* attrib_list);
EGLBoolean fex_eglDestroyContext(EGLDisplay dpy, EGLContext ctx);
EGLBoolean fex_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx);
EGLBoolean fex_eglSwapInterval(EGLDisplay dpy, EGLint interval);
EGLBoolean fex_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);

} // extern "C"
