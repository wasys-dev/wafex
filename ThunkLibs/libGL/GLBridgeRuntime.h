// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/GpuBridgeABI.h"

#include <cstdint>

extern "C" {

typedef void* SDL_GLContext;
struct SDL_Window;

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef unsigned char GLubyte;
typedef float GLfloat;
typedef char GLchar;
typedef ptrdiff_t GLsizeiptr;

#define GL_FALSE 0u
#define GL_TRUE 1u
#define GL_NO_ERROR 0u
#define GL_VERTEX_SHADER 0x8B31u
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_ARRAY_BUFFER 0x8892u
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#define GL_TEXTURE_2D 0x0DE1u
#define GL_TEXTURE0 0x84C0u
#define GL_TEXTURE_MAG_FILTER 0x2800u
#define GL_TEXTURE_MIN_FILTER 0x2801u
#define GL_TEXTURE_WRAP_S 0x2802u
#define GL_TEXTURE_WRAP_T 0x2803u
#define GL_DEPTH_TEST 0x0B71u
#define GL_BLEND 0x0BE2u
#define GL_SCISSOR_TEST 0x0C11u
#define GL_CULL_FACE 0x0B44u
#define GL_LESS 0x0201u
#define GL_SRC_ALPHA 0x0302u
#define GL_ONE_MINUS_SRC_ALPHA 0x0303u
#define GL_COLOR_BUFFER_BIT 0x00004000u
#define GL_TRIANGLES 0x0004u
#define GL_FLOAT 0x1406u
#define GL_UNSIGNED_SHORT 0x1403u
#define GL_UNSIGNED_INT 0x1405u
#define GL_RGBA 0x1908u
#define GL_UNSIGNED_BYTE 0x1401u
#define GL_STATIC_DRAW 0x88E4u
#define GL_VENDOR 0x1F00u
#define GL_RENDERER 0x1F01u
#define GL_VERSION 0x1F02u
#define GL_SHADING_LANGUAGE_VERSION 0x8B8Cu
#define GL_VIEWPORT 0x0BA2u
#define GL_MAX_TEXTURE_SIZE 0x0D33u
#define GL_CURRENT_PROGRAM 0x8B8Du
#define GL_ARRAY_BUFFER_BINDING 0x8894u
#define GL_TEXTURE_BINDING_2D 0x8069u
#define GL_COMPILE_STATUS 0x8B81u
#define GL_LINK_STATUS 0x8B82u
#define GL_INFO_LOG_LENGTH 0x8B84u
#define GL_FRAMEBUFFER 0x8D40u
#define GL_COLOR_ATTACHMENT0 0x8CE0u
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5u

void fex_glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void fex_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void fex_glClear(GLbitfield mask);
GLuint fex_glCreateShader(GLenum type);
void fex_glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length);
void fex_glCompileShader(GLuint shader);
GLuint fex_glCreateProgram(void);
void fex_glAttachShader(GLuint program, GLuint shader);
void fex_glLinkProgram(GLuint program);
void fex_glUseProgram(GLuint program);
void fex_glGenBuffers(GLsizei n, GLuint* buffers);
void fex_glBindBuffer(GLenum target, GLuint buffer);
void fex_glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage);
void fex_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                               GLsizei stride, const void* pointer);
void fex_glGenTextures(GLsizei n, GLuint* textures);
void fex_glBindTexture(GLenum target, GLuint texture);
void fex_glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                      GLsizei height, GLint border, GLenum format, GLenum type, const void* pixels);
void fex_glDrawArrays(GLenum mode, GLint first, GLsizei count);
void fex_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices);
void fex_glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount);
void fex_glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void* indices,
                                 GLsizei instancecount);
void fex_glVertexAttribDivisor(GLuint index, GLuint divisor);
void fex_glGenerateMipmap(GLenum target);
void fex_glFlush(void);
void fex_glFinish(void);
void fex_glEnable(GLenum cap);
void fex_glDisable(GLenum cap);
void fex_glDepthFunc(GLenum func);
void fex_glBlendFunc(GLenum sfactor, GLenum dfactor);
void fex_glScissor(GLint x, GLint y, GLsizei width, GLsizei height);
GLint fex_glGetUniformLocation(GLuint program, const GLchar* name);
void fex_glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void fex_glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
void fex_glUniform4fv(GLint location, GLsizei count, const GLfloat* value);
void fex_glUniform1i(GLint location, GLint v0);
void fex_glActiveTexture(GLenum texture);
void fex_glTexParameteri(GLenum target, GLenum pname, GLint param);
void fex_glGenVertexArrays(GLsizei n, GLuint* arrays);
void fex_glBindVertexArray(GLuint array);
GLenum fex_glGetError(void);
const GLubyte* fex_glGetString(GLenum name);
void fex_glGetIntegerv(GLenum pname, GLint* data);
void fex_glBindAttribLocation(GLuint program, GLuint index, const GLchar* name);
void fex_glEnableVertexAttribArray(GLuint index);
void fex_glDisableVertexAttribArray(GLuint index);
void fex_glGetShaderiv(GLuint shader, GLenum pname, GLint* params);
void fex_glGetProgramiv(GLuint program, GLenum pname, GLint* params);
void fex_glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog);
void fex_glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog);
void fex_glGenFramebuffers(GLsizei n, GLuint* framebuffers);
void fex_glBindFramebuffer(GLenum target, GLuint framebuffer);
void fex_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                GLint level);
GLenum fex_glCheckFramebufferStatus(GLenum target);
void fex_glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers);
void fex_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                         GLsizei height, GLenum format, GLenum type, const void* pixels);
void fex_glDeleteBuffers(GLsizei n, const GLuint* buffers);
void fex_glDeleteTextures(GLsizei n, const GLuint* textures);
void fex_glDeleteShader(GLuint shader);
void fex_glDeleteProgram(GLuint program);
void fex_glDeleteVertexArrays(GLsizei n, const GLuint* arrays);
void fex_glCullFace(GLenum mode);
void fex_glFrontFace(GLenum mode);
void fex_glUniform1f(GLint location, GLfloat v0);
void fex_glUniform2f(GLint location, GLfloat v0, GLfloat v1);
void fex_glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2);
void fex_glUniform3fv(GLint location, GLsizei count, const GLfloat* value);
void fex_glUniform1fv(GLint location, GLsizei count, const GLfloat* value);

// GL 1.x fixed-function compatibility (matrix stack, lighting, display lists, immediate mode).
void fex_glMatrixMode(GLenum mode);
void fex_glLoadIdentity(void);
void fex_glPushMatrix(void);
void fex_glPopMatrix(void);
void fex_glFrustum(double left, double right, double bottom, double top, double near_val, double far_val);
void fex_glTranslatef(GLfloat x, GLfloat y, GLfloat z);
void fex_glTranslated(double x, double y, double z);
void fex_glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z);
void fex_glLightfv(GLenum light, GLenum pname, const GLfloat* params);
void fex_glMaterialfv(GLenum face, GLenum pname, const GLfloat* params);
void fex_glShadeModel(GLenum mode);
void fex_glDrawBuffer(GLenum mode);
GLuint fex_glGenLists(GLsizei range);
void fex_glDeleteLists(GLuint list, GLsizei range);
void fex_glNewList(GLuint list, GLenum mode);
void fex_glEndList(void);
void fex_glCallList(GLuint list);
void fex_glBegin(GLenum mode);
void fex_glEnd(void);
void fex_glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz);
void fex_glVertex3f(GLfloat x, GLfloat y, GLfloat z);

// glX compatibility helpers.
uintptr_t fex_glXCreateContext(uintptr_t dpy, uintptr_t vis, uintptr_t share_list, int direct);
void fex_glXDestroyContext(uintptr_t dpy, uintptr_t ctx);
int fex_glXMakeCurrent(uintptr_t dpy, uintptr_t drawable, uintptr_t ctx);
void fex_glXSwapBuffers(uintptr_t dpy, uintptr_t drawable);

SDL_GLContext fex_SDL_GL_CreateContext(SDL_Window* window);
void fex_SDL_GL_DeleteContext(SDL_GLContext context);
void fex_SDL_GL_SwapWindow(SDL_Window* window);

} // extern "C"

namespace fex::gpu {

struct GpuBridgeConfig {
  uint32_t cmd_ring_data_bytes = 64u * 1024u;
  uint32_t staging_bytes = 256u * 1024u;
};

struct GpuContextState;

using ClientArrayReadFn = bool (*)(void* dst, uint64_t guest_addr, size_t bytes);
void SetClientArrayReader(ClientArrayReadFn reader) noexcept;

GpuContextState* CreateGpuContext(int32_t disp_handle, const GpuBridgeConfig& cfg = {});
void DestroyGpuContext(GpuContextState* ctx);
void MakeGpuContextCurrent(GpuContextState* ctx);
GpuContextState* GetCurrentGpuContext() noexcept;
int32_t GetGpuContextHandle(const GpuContextState* ctx) noexcept;
int32_t GetGpuContextDispHandle(const GpuContextState* ctx) noexcept;
const FexGpuCmdRingHeader* GetGpuCmdRingHeader(const GpuContextState* ctx) noexcept;
uint32_t GetGpuStagingOffset(const GpuContextState* ctx) noexcept;
int32_t SubmitGpuContext(GpuContextState* ctx, uint32_t flags);
void SetGpuSwapInterval(GpuContextState* ctx, uint32_t interval) noexcept;
void ResetGpuBridgeForTesting() noexcept;

} // namespace fex::gpu
