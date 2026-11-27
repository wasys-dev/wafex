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
typedef float GLfloat;
typedef const char GLchar;
typedef ptrdiff_t GLsizeiptr;

#define GL_VERTEX_SHADER 0x8B31u
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_ARRAY_BUFFER 0x8892u
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#define GL_TEXTURE_2D 0x0DE1u
#define GL_COLOR_BUFFER_BIT 0x00004000u
#define GL_TRIANGLES 0x0004u
#define GL_FLOAT 0x1406u
#define GL_UNSIGNED_SHORT 0x1403u
#define GL_UNSIGNED_INT 0x1405u
#define GL_RGBA 0x1908u
#define GL_UNSIGNED_BYTE 0x1401u
#define GL_STATIC_DRAW 0x88E4u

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
void fex_glFlush(void);
void fex_glFinish(void);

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
