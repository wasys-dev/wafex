// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "EGLBridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<> struct fex_gen_config<&::fex_eglGetDisplay> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglInitialize> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglTerminate> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglChooseConfig> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglCreateWindowSurface> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglDestroySurface> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglCreateContext> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglDestroyContext> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglMakeCurrent> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglSwapInterval> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglSwapBuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglBindAPI> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglCreatePixmapSurface> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglGetConfigAttrib> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglQuerySurface> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_eglQueryContext> : fexgen::custom_host_impl {};
