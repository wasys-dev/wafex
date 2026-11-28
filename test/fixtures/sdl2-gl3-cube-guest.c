// SPDX-License-Identifier: MIT
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "SDL2ThinABI.h"

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;
typedef long GLsizeiptr;

#define GL_FALSE 0u
#define GL_TRIANGLES 0x0004u
#define GL_LESS 0x0201u
#define GL_DEPTH_TEST 0x0B71u
#define GL_TEXTURE_2D 0x0DE1u
#define GL_UNSIGNED_BYTE 0x1401u
#define GL_FLOAT 0x1406u
#define GL_RGBA 0x1908u
#define GL_NEAREST 0x2600
#define GL_TEXTURE_MAG_FILTER 0x2800u
#define GL_TEXTURE_MIN_FILTER 0x2801u
#define GL_COLOR_DEPTH_BITS 0x4100u
#define GL_TEXTURE0 0x84C0u
#define GL_ARRAY_BUFFER 0x8892u
#define GL_STATIC_DRAW 0x88E4u
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_VERTEX_SHADER 0x8B31u

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear(GLbitfield mask);
void glEnable(GLenum cap);
void glDepthFunc(GLenum func);
GLuint glCreateShader(GLenum type);
void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length);
void glCompileShader(GLuint shader);
GLuint glCreateProgram(void);
void glAttachShader(GLuint program, GLuint shader);
void glLinkProgram(GLuint program);
void glUseProgram(GLuint program);
GLint glGetUniformLocation(GLuint program, const GLchar* name);
void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void glUniform1i(GLint location, GLint v0);
void glGenVertexArrays(GLsizei n, GLuint* arrays);
void glBindVertexArray(GLuint array);
void glGenBuffers(GLsizei n, GLuint* buffers);
void glBindBuffer(GLenum target, GLuint buffer);
void glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage);
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void* pointer);
void glGenTextures(GLsizei n, GLuint* textures);
void glActiveTexture(GLenum texture);
void glBindTexture(GLenum target, GLuint texture);
void glTexParameteri(GLenum target, GLenum pname, GLint param);
void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                  GLsizei height, GLint border, GLenum format, GLenum type, const void* pixels);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glFinish(void);

static void BuildMvpMatrix(float angle_rad, float out[16]) {
  const float c = cosf(angle_rad);
  const float s = sinf(angle_rad);
  const float c2 = cosf(angle_rad * 0.5f);
  const float s2 = sinf(angle_rad * 0.5f);

  // Simple perspective + Y/X rotation for [-0.5, 0.5]^3 cube at z = -2.4.
  const float f = 1.8f;
  const float n = 0.1f;
  const float farp = 10.0f;
  const float p22 = (farp + n) / (n - farp);
  const float p32 = (2.0f * farp * n) / (n - farp);

  // Model-view: R_x(angle*0.5) * R_y(angle) translated by (0, 0, -2.4).
  const float m00 = c;
  const float m01 = 0.0f;
  const float m02 = -s;
  const float m10 = s2 * s;
  const float m11 = c2;
  const float m12 = s2 * c;
  const float m20 = c2 * s;
  const float m21 = -s2;
  const float m22 = c2 * c;
  const float tz = -2.4f;

  // Column-major P * MV.
  out[0] = f * m00;  out[1] = f * m10;  out[2] = p22 * m20;  out[3] = -m20;
  out[4] = f * m01;  out[5] = f * m11;  out[6] = p22 * m21;  out[7] = -m21;
  out[8] = f * m02;  out[9] = f * m12;  out[10] = p22 * m22; out[11] = -m22;
  out[12] = 0.0f;    out[13] = 0.0f;    out[14] = p22 * tz + p32; out[15] = -tz;
}

int main(void) {
  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }

  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

  SDL_Window* win = SDL_CreateWindow("cube", 0, 0, 256, 256, SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
  if (!win) {
    fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
    return 2;
  }

  SDL_GLContext ctx = SDL_GL_CreateContext(win);
  if (!ctx || SDL_GL_MakeCurrent(win, ctx) != 0) {
    fprintf(stderr, "SDL_GL_CreateContext/MakeCurrent failed: %s\n", SDL_GetError());
    return 3;
  }

  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LESS);
  glViewport(0, 0, 256, 256);

  // 36 vertices: (x, y, z, u, v).
  static const float kCubeVerts[36 * 5] = {
      // Front (+Z)
      -0.5f, -0.5f,  0.5f, 0.0f, 0.0f,  0.5f, -0.5f,  0.5f, 1.0f, 0.0f,  0.5f,  0.5f,  0.5f, 1.0f, 1.0f,
      -0.5f, -0.5f,  0.5f, 0.0f, 0.0f,  0.5f,  0.5f,  0.5f, 1.0f, 1.0f, -0.5f,  0.5f,  0.5f, 0.0f, 1.0f,
      // Back (-Z)
       0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f, -0.5f, -0.5f, 1.0f, 0.0f, -0.5f,  0.5f, -0.5f, 1.0f, 1.0f,
       0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f,  0.5f, -0.5f, 1.0f, 1.0f,  0.5f,  0.5f, -0.5f, 0.0f, 1.0f,
      // Left (-X)
      -0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f, -0.5f,  0.5f, 1.0f, 0.0f, -0.5f,  0.5f,  0.5f, 1.0f, 1.0f,
      -0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f,  0.5f,  0.5f, 1.0f, 1.0f, -0.5f,  0.5f, -0.5f, 0.0f, 1.0f,
      // Right (+X)
       0.5f, -0.5f,  0.5f, 0.0f, 0.0f,  0.5f, -0.5f, -0.5f, 1.0f, 0.0f,  0.5f,  0.5f, -0.5f, 1.0f, 1.0f,
       0.5f, -0.5f,  0.5f, 0.0f, 0.0f,  0.5f,  0.5f, -0.5f, 1.0f, 1.0f,  0.5f,  0.5f,  0.5f, 0.0f, 1.0f,
      // Top (+Y)
      -0.5f,  0.5f,  0.5f, 0.0f, 0.0f,  0.5f,  0.5f,  0.5f, 1.0f, 0.0f,  0.5f,  0.5f, -0.5f, 1.0f, 1.0f,
      -0.5f,  0.5f,  0.5f, 0.0f, 0.0f,  0.5f,  0.5f, -0.5f, 1.0f, 1.0f, -0.5f,  0.5f, -0.5f, 0.0f, 1.0f,
      // Bottom (-Y)
      -0.5f, -0.5f, -0.5f, 0.0f, 0.0f,  0.5f, -0.5f, -0.5f, 1.0f, 0.0f,  0.5f, -0.5f,  0.5f, 1.0f, 1.0f,
      -0.5f, -0.5f, -0.5f, 0.0f, 0.0f,  0.5f, -0.5f,  0.5f, 1.0f, 1.0f, -0.5f, -0.5f,  0.5f, 0.0f, 1.0f,
  };

  GLuint vao = 0;
  GLuint vbo = 0;
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(kCubeVerts), kCubeVerts, GL_STATIC_DRAW);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * (GLsizei)sizeof(float), (const void*)0);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * (GLsizei)sizeof(float),
                        (const void*)(3 * sizeof(float)));

  // 8x8 colored checkerboard RGBA texture.
  uint8_t tex_pixels[8 * 8 * 4];
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 8; ++x) {
      const int idx = (y * 8 + x) * 4;
      const int checker = (x ^ y) & 1;
      tex_pixels[idx + 0] = checker ? 240u : 40u;
      tex_pixels[idx + 1] = checker ? 245u : 130u;
      tex_pixels[idx + 2] = 255u;
      tex_pixels[idx + 3] = 255u;
    }
  }
  GLuint tex = 0;
  glGenTextures(1, &tex);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_pixels);

  static const char* kVs =
      "#version 300 es\n"
      "layout(location=0) in vec3 aPos;\n"
      "layout(location=1) in vec2 aUv;\n"
      "uniform mat4 uMVP;\n"
      "out vec2 vUv;\n"
      "void main() {\n"
      "  vUv = aUv;\n"
      "  gl_Position = uMVP * vec4(aPos, 1.0);\n"
      "}\n";
  static const char* kFs =
      "#version 300 es\n"
      "precision mediump float;\n"
      "in vec2 vUv;\n"
      "uniform sampler2D uTex;\n"
      "out vec4 FragColor;\n"
      "void main() {\n"
      "  FragColor = texture(uTex, vUv);\n"
      "}\n";

  GLuint vs = glCreateShader(GL_VERTEX_SHADER);
  glShaderSource(vs, 1, &kVs, NULL);
  glCompileShader(vs);
  GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
  glShaderSource(fs, 1, &kFs, NULL);
  glCompileShader(fs);
  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  glUseProgram(prog);

  const GLint loc_mvp = glGetUniformLocation(prog, "uMVP");
  const GLint loc_tex = glGetUniformLocation(prog, "uTex");

  const float angles[3] = {0.35f, 0.85f, 1.35f};
  for (int frame = 0; frame < 3; ++frame) {
    float mvp[16];
    BuildMvpMatrix(angles[frame], mvp);
    glClearColor(0.08f, 0.12f, 0.22f, 1.0f);
    glClear(GL_COLOR_DEPTH_BITS);
    glUniformMatrix4fv(loc_mvp, 1, GL_FALSE, mvp);
    glUniform1i(loc_tex, 0);
    glDrawArrays(GL_TRIANGLES, 0, 36);
    SDL_GL_SwapWindow(win);
  }
  glFinish();

  SDL_GL_DeleteContext(ctx);
  SDL_DestroyWindow(win);
  SDL_Quit();

  printf("SDL2_GL3_CUBE_OK frames=3\n");
  fflush(stdout);
  return 0;
}
