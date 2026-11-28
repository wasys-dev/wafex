// SPDX-License-Identifier: MIT
#include "GLBridgeRuntime.h"
#include "common/Guest.h"

#include "thunkgen_guest_libGL.inl"

LOAD_LIB(libGL)

extern "C" {
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { fex_glViewport(x, y, w, h); }
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { fex_glClearColor(r, g, b, a); }
void glClear(GLbitfield mask) { fex_glClear(mask); }
GLuint glCreateShader(GLenum type) { return fex_glCreateShader(type); }
void glShaderSource(GLuint s, GLsizei c, const GLchar* const* str, const GLint* len) { fex_glShaderSource(s, c, str, len); }
void glCompileShader(GLuint s) { fex_glCompileShader(s); }
GLuint glCreateProgram(void) { return fex_glCreateProgram(); }
void glAttachShader(GLuint p, GLuint s) { fex_glAttachShader(p, s); }
void glLinkProgram(GLuint p) { fex_glLinkProgram(p); }
void glUseProgram(GLuint p) { fex_glUseProgram(p); }
void glGenBuffers(GLsizei n, GLuint* b) { fex_glGenBuffers(n, b); }
void glBindBuffer(GLenum t, GLuint b) { fex_glBindBuffer(t, b); }
void glBufferData(GLenum t, GLsizeiptr sz, const void* d, GLenum u) { fex_glBufferData(t, sz, d, u); }
void glVertexAttribPointer(GLuint i, GLint sz, GLenum t, GLboolean norm, GLsizei st, const void* p) { fex_glVertexAttribPointer(i, sz, t, norm, st, p); }
void glGenTextures(GLsizei n, GLuint* t) { fex_glGenTextures(n, t); }
void glBindTexture(GLenum t, GLuint tex) { fex_glBindTexture(t, tex); }
void glTexImage2D(GLenum t, GLint lvl, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum fmt, GLenum tp, const void* px) { fex_glTexImage2D(t, lvl, ifmt, w, h, b, fmt, tp, px); }
void glDrawArrays(GLenum m, GLint f, GLsizei c) { fex_glDrawArrays(m, f, c); }
void glDrawElements(GLenum m, GLsizei c, GLenum t, const void* idx) { fex_glDrawElements(m, c, t, idx); }
void glFlush(void) { fex_glFlush(); }
void glFinish(void) { fex_glFinish(); }
} // extern "C"
