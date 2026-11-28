// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "GLBridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<> struct fex_gen_config<&::fex_glViewport> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glClearColor> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glClear> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glCreateShader> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glShaderSource> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glCompileShader> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glCreateProgram> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glAttachShader> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glLinkProgram> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUseProgram> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGenBuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBindBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBufferData> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glVertexAttribPointer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGenTextures> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBindTexture> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glTexImage2D> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDrawArrays> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDrawElements> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glFlush> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glFinish> : fexgen::custom_host_impl {};
