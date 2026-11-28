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
template<> struct fex_gen_config<&::fex_glEnable> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDisable> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDepthFunc> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBlendFunc> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glScissor> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGetUniformLocation> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniformMatrix4fv> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform4f> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform4fv> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform1i> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glActiveTexture> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glTexParameteri> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGenVertexArrays> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBindVertexArray> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGetError> : fexgen::custom_host_impl {};
int FEXWasmGLCopyString(GLenum name, uint64_t dst_guest_addr, uint32_t capacity);
template<> struct fex_gen_config<&::FEXWasmGLCopyString> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGetIntegerv> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBindAttribLocation> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glEnableVertexAttribArray> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDisableVertexAttribArray> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGetShaderiv> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGetProgramiv> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glGenFramebuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glBindFramebuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glFramebufferTexture2D> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glCheckFramebufferStatus> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDeleteFramebuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glTexSubImage2D> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDeleteBuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDeleteTextures> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDeleteShader> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDeleteProgram> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glDeleteVertexArrays> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glCullFace> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glFrontFace> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform1f> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform2f> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform3f> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform3fv> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_glUniform1fv> : fexgen::custom_host_impl {};
