// SPDX-License-Identifier: MIT
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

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

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id);
EGLBoolean eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor);
EGLBoolean eglTerminate(EGLDisplay dpy);
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint* attrib_list, EGLConfig* configs,
                           EGLint config_size, EGLint* num_config);
EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                  EGLNativeWindowType win, const EGLint* attrib_list);
EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface);
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                            const EGLint* attrib_list);
EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx);
EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx);
EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;
typedef ptrdiff_t GLsizeiptr;

#define GL_VERTEX_SHADER 0x8B31u
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_ARRAY_BUFFER 0x8892u
#define GL_COLOR_BUFFER_BIT 0x00004000u
#define GL_TRIANGLES 0x0004u
#define GL_FLOAT 0x1406u
#define GL_STATIC_DRAW 0x88E4u

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear(GLbitfield mask);
GLuint glCreateShader(GLenum type);
void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length);
void glCompileShader(GLuint shader);
GLuint glCreateProgram(void);
void glAttachShader(GLuint program, GLuint shader);
void glLinkProgram(GLuint program);
void glUseProgram(GLuint program);
void glGenBuffers(GLsizei n, GLuint* buffers);
void glBindBuffer(GLenum target, GLuint buffer);
void glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage);
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void* pointer);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glFinish(void);

int main(void) {
  EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (dpy == EGL_NO_DISPLAY) {
    fprintf(stderr, "eglGetDisplay failed\n");
    return 1;
  }

  EGLint maj = 0, min = 0;
  if (eglInitialize(dpy, &maj, &min) != EGL_TRUE) {
    fprintf(stderr, "eglInitialize failed\n");
    return 2;
  }

  const EGLint cfg_attribs[] = {EGL_NONE};
  EGLConfig cfg = NULL;
  EGLint num_cfg = 0;
  if (eglChooseConfig(dpy, cfg_attribs, &cfg, 1, &num_cfg) != EGL_TRUE || num_cfg < 1) {
    fprintf(stderr, "eglChooseConfig failed\n");
    return 3;
  }

  EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)1, NULL);
  if (surf == EGL_NO_SURFACE) {
    fprintf(stderr, "eglCreateWindowSurface failed\n");
    return 4;
  }

  EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
  if (ctx == EGL_NO_CONTEXT) {
    fprintf(stderr, "eglCreateContext failed\n");
    return 5;
  }

  if (eglMakeCurrent(dpy, surf, surf, ctx) != EGL_TRUE) {
    fprintf(stderr, "eglMakeCurrent failed\n");
    return 6;
  }

  static const char* kVsSrc =
      "#version 300 es\n"
      "layout(location = 0) in vec2 a_pos;\n"
      "out vec3 v_col;\n"
      "void main() {\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "  v_col = vec3(0.5 + 0.5 * a_pos.x, 0.5 + 0.5 * a_pos.y, 0.8);\n"
      "}\n";

  static const char* kFsSrc =
      "#version 300 es\n"
      "precision mediump float;\n"
      "in vec3 v_col;\n"
      "out vec4 fragColor;\n"
      "void main() {\n"
      "  fragColor = vec4(v_col, 1.0);\n"
      "}\n";

  GLuint vs = glCreateShader(GL_VERTEX_SHADER);
  glShaderSource(vs, 1, &kVsSrc, NULL);
  glCompileShader(vs);

  GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
  glShaderSource(fs, 1, &kFsSrc, NULL);
  glCompileShader(fs);

  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  glUseProgram(prog);

  const float verts[6] = {-0.8f, -0.8f, 0.8f, -0.8f, 0.0f, 0.8f};
  GLuint vbo = 0;
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(verts), verts, GL_STATIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, 0, 8, (const void*)0);

  glViewport(0, 0, 128, 128);
  int frames = 0;
  for (int i = 0; i < 2; ++i) {
    glClearColor(0.05f, 0.10f, 0.25f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (eglSwapBuffers(dpy, surf) != EGL_TRUE) {
      fprintf(stderr, "eglSwapBuffers failed on frame %d\n", i);
      return 7;
    }
    ++frames;
  }
  glFinish();

  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, ctx);
  eglDestroySurface(dpy, surf);
  eglTerminate(dpy);

  printf("EGL_GL_HW_DRAW_OK frames=%d\n", frames);
  printf("::vm-test::pass\n");
  fflush(stdout);
  return 0;
}
