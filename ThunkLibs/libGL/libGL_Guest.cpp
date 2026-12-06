// SPDX-License-Identifier: MIT
#include "GLBridgeRuntime.h"
#include "common/Guest.h"

#include <stdlib.h>
#include <string.h>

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
void glDrawArraysInstanced(GLenum m, GLint f, GLsizei c, GLsizei ic) { fex_glDrawArraysInstanced(m, f, c, ic); }
void glDrawElementsInstanced(GLenum m, GLsizei c, GLenum t, const void* idx, GLsizei ic) {
  fex_glDrawElementsInstanced(m, c, t, idx, ic);
}
void glVertexAttribDivisor(GLuint idx, GLuint div) { fex_glVertexAttribDivisor(idx, div); }
void glGenerateMipmap(GLenum target) { fex_glGenerateMipmap(target); }
void glFlush(void) { fex_glFlush(); }
void glFinish(void) { fex_glFinish(); }
void glEnable(GLenum cap) { fex_glEnable(cap); }
void glDisable(GLenum cap) { fex_glDisable(cap); }
void glDepthFunc(GLenum func) { fex_glDepthFunc(func); }
void glBlendFunc(GLenum sfactor, GLenum dfactor) { fex_glBlendFunc(sfactor, dfactor); }
void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) { fex_glScissor(x, y, width, height); }
GLint glGetUniformLocation(GLuint program, const GLchar* name) { return fex_glGetUniformLocation(program, name); }
void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) { fex_glUniformMatrix4fv(location, count, transpose, value); }
void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { fex_glUniform4f(location, v0, v1, v2, v3); }
void glUniform4fv(GLint location, GLsizei count, const GLfloat* value) { fex_glUniform4fv(location, count, value); }
void glUniform1i(GLint location, GLint v0) { fex_glUniform1i(location, v0); }
void glActiveTexture(GLenum texture) { fex_glActiveTexture(texture); }
void glTexParameteri(GLenum target, GLenum pname, GLint param) { fex_glTexParameteri(target, pname, param); }
void glGenVertexArrays(GLsizei n, GLuint* arrays) { fex_glGenVertexArrays(n, arrays); }
void glBindVertexArray(GLuint array) { fex_glBindVertexArray(array); }
GLenum glGetError(void) { return fex_glGetError(); }
const GLubyte* glGetString(GLenum name) {
  static __thread char str_buf[128] = {};
  str_buf[0] = '\0';
  (void)fexfn_pack_FEXWasmGLCopyString(name, reinterpret_cast<uint64_t>(str_buf), sizeof(str_buf));
  return reinterpret_cast<const GLubyte*>(str_buf);
}
void glGetIntegerv(GLenum pname, GLint* data) { fex_glGetIntegerv(pname, data); }
void glBindAttribLocation(GLuint program, GLuint index, const GLchar* name) { fex_glBindAttribLocation(program, index, name); }
void glEnableVertexAttribArray(GLuint index) { fex_glEnableVertexAttribArray(index); }
void glDisableVertexAttribArray(GLuint index) { fex_glDisableVertexAttribArray(index); }
void glGetShaderiv(GLuint shader, GLenum pname, GLint* params) { fex_glGetShaderiv(shader, pname, params); }
void glGetProgramiv(GLuint program, GLenum pname, GLint* params) { fex_glGetProgramiv(program, pname, params); }
void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
  (void)shader;
  if (length) *length = 0;
  if (infoLog && bufSize > 0) infoLog[0] = '\0';
}
void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
  (void)program;
  if (length) *length = 0;
  if (infoLog && bufSize > 0) infoLog[0] = '\0';
}
void glGenFramebuffers(GLsizei n, GLuint* framebuffers) { fex_glGenFramebuffers(n, framebuffers); }
void glBindFramebuffer(GLenum target, GLuint framebuffer) { fex_glBindFramebuffer(target, framebuffer); }
void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                            GLint level) {
  fex_glFramebufferTexture2D(target, attachment, textarget, texture, level);
}
GLenum glCheckFramebufferStatus(GLenum target) { return fex_glCheckFramebufferStatus(target); }
void glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
  fex_glDeleteFramebuffers(n, framebuffers);
}
void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                     GLsizei height, GLenum format, GLenum type, const void* pixels) {
  fex_glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, pixels);
}
void glDeleteBuffers(GLsizei n, const GLuint* buffers) { fex_glDeleteBuffers(n, buffers); }
void glDeleteTextures(GLsizei n, const GLuint* textures) { fex_glDeleteTextures(n, textures); }
void glDeleteShader(GLuint shader) { fex_glDeleteShader(shader); }
void glDeleteProgram(GLuint program) { fex_glDeleteProgram(program); }
void glDeleteVertexArrays(GLsizei n, const GLuint* arrays) { fex_glDeleteVertexArrays(n, arrays); }
void glCullFace(GLenum mode) { fex_glCullFace(mode); }
void glFrontFace(GLenum mode) { fex_glFrontFace(mode); }
void glUniform1f(GLint location, GLfloat v0) { fex_glUniform1f(location, v0); }
void glUniform2f(GLint location, GLfloat v0, GLfloat v1) { fex_glUniform2f(location, v0, v1); }
void glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
  fex_glUniform3f(location, v0, v1, v2);
}
void glUniform3fv(GLint location, GLsizei count, const GLfloat* value) {
  fex_glUniform3fv(location, count, value);
}
void glUniform1fv(GLint location, GLsizei count, const GLfloat* value) {
  fex_glUniform1fv(location, count, value);
}

void glMatrixMode(GLenum mode) { fex_glMatrixMode(mode); }
void glLoadIdentity(void) { fex_glLoadIdentity(); }
void glPushMatrix(void) { fex_glPushMatrix(); }
void glPopMatrix(void) { fex_glPopMatrix(); }
void glFrustum(double left, double right, double bottom, double top, double near_val, double far_val) {
  fex_glFrustum(left, right, bottom, top, near_val, far_val);
}
void glTranslatef(GLfloat x, GLfloat y, GLfloat z) { fex_glTranslatef(x, y, z); }
void glTranslated(double x, double y, double z) { fex_glTranslated(x, y, z); }
void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) { fex_glRotatef(angle, x, y, z); }
void glLightfv(GLenum light, GLenum pname, const GLfloat* params) { fex_glLightfv(light, pname, params); }
void glMaterialfv(GLenum face, GLenum pname, const GLfloat* params) {
  fex_glMaterialfv(face, pname, params);
}
void glShadeModel(GLenum mode) { fex_glShadeModel(mode); }
void glDrawBuffer(GLenum mode) { fex_glDrawBuffer(mode); }
GLuint glGenLists(GLsizei range) { return fex_glGenLists(range); }
void glDeleteLists(GLuint list, GLsizei range) { fex_glDeleteLists(list, range); }
void glNewList(GLuint list, GLenum mode) { fex_glNewList(list, mode); }
void glEndList(void) { fex_glEndList(); }
void glCallList(GLuint list) { fex_glCallList(list); }
void glBegin(GLenum mode) { fex_glBegin(mode); }
void glEnd(void) { fex_glEnd(); }
void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz) { fex_glNormal3f(nx, ny, nz); }
void glVertex3f(GLfloat x, GLfloat y, GLfloat z) { fex_glVertex3f(x, y, z); }

typedef struct FexXVisualInfo64 {
  void* visual;
  unsigned long visualid;
  int screen;
  int depth;
  int c_class;
  int pad;
  unsigned long red_mask;
  unsigned long green_mask;
  unsigned long blue_mask;
  int colormap_size;
  int bits_per_rgb;
} FexXVisualInfo64;

void* glXChooseVisual(void* dpy, int screen, int* attribList) {
  (void)dpy;
  (void)attribList;
  static_assert(sizeof(FexXVisualInfo64) == 64, "FexXVisualInfo64 ABI size mismatch");
  auto* vi = static_cast<FexXVisualInfo64*>(calloc(1, sizeof(FexXVisualInfo64)));
  if (!vi) return nullptr;
  vi->visual = reinterpret_cast<void*>(uintptr_t{0x21});
  vi->visualid = 0x21ul;
  vi->screen = screen;
  vi->depth = 24;
  vi->c_class = 4;
  vi->red_mask = 0xff0000ul;
  vi->green_mask = 0x00ff00ul;
  vi->blue_mask = 0x0000fful;
  vi->colormap_size = 256;
  vi->bits_per_rgb = 8;
  return vi;
}

void* glXCreateContext(void* dpy, void* vis, void* shareList, int direct) {
  return reinterpret_cast<void*>(
      fex_glXCreateContext(reinterpret_cast<uintptr_t>(dpy), reinterpret_cast<uintptr_t>(vis),
                           reinterpret_cast<uintptr_t>(shareList), direct));
}

void glXDestroyContext(void* dpy, void* ctx) {
  fex_glXDestroyContext(reinterpret_cast<uintptr_t>(dpy), reinterpret_cast<uintptr_t>(ctx));
}

int glXMakeCurrent(void* dpy, uintptr_t drawable, void* ctx) {
  return fex_glXMakeCurrent(reinterpret_cast<uintptr_t>(dpy), drawable,
                            reinterpret_cast<uintptr_t>(ctx));
}

void glXSwapBuffers(void* dpy, uintptr_t drawable) {
  fex_glXSwapBuffers(reinterpret_cast<uintptr_t>(dpy), drawable);
}

void glXQueryDrawable(void* dpy, uintptr_t draw, int attribute, unsigned int* value) {
  (void)dpy;
  (void)draw;
  if (!value) return;
  if (attribute == 0x801D || attribute == 0x801E) {
    *value = 300u;
  } else {
    *value = 0u;
  }
}

const char* glXQueryExtensionsString(void* dpy, int screen) {
  (void)dpy;
  (void)screen;
  return "";
}

void* glXGetProcAddressARB(const GLubyte* procName) {
  (void)procName;
  return nullptr;
}
} // extern "C"
