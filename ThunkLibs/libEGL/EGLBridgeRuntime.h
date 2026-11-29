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
typedef unsigned int EGLenum;
typedef int32_t EGLint;

#define EGL_FALSE 0u
#define EGL_TRUE 1u
#define EGL_DEFAULT_DISPLAY ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NONE 0x3038
#define EGL_BUFFER_SIZE 0x3020
#define EGL_ALPHA_SIZE 0x3021
#define EGL_BLUE_SIZE 0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE 0x3024
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_CONFIG_ID 0x3028
#define EGL_NATIVE_VISUAL_ID 0x302E
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT 0x0001
#define EGL_PIXMAP_BIT 0x0002
#define EGL_WINDOW_BIT 0x0004
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_OPENGL_BIT 0x0008
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_BACK_BUFFER 0x3084
#define EGL_RENDER_BUFFER 0x3086
#define EGL_CLIENT_APIS 0x308D
#define EGL_CONTEXT_CLIENT_TYPE 0x3097
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_OPENGL_ES_API 0x30A0u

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
EGLBoolean fex_eglBindAPI(EGLenum api);
EGLSurface fex_eglCreatePixmapSurface(EGLDisplay dpy, EGLConfig config,
                                      uintptr_t pixmap, const EGLint* attrib_list);
EGLBoolean fex_eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config,
                                  EGLint attribute, EGLint* value);
EGLBoolean fex_eglQuerySurface(EGLDisplay dpy, EGLSurface surface,
                               EGLint attribute, EGLint* value);
EGLBoolean fex_eglQueryContext(EGLDisplay dpy, EGLContext ctx,
                               EGLint attribute, EGLint* value);
const char* fex_eglQueryString(EGLDisplay dpy, EGLint name);

} // extern "C"
