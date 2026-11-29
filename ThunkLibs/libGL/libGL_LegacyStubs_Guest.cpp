// SPDX-License-Identifier: MIT
// Auto-generated clean-room legacy GL stubs for Xwayland compatibility.
#include "GLBridgeRuntime.h"

extern "C" {

typedef void GLvoid;
typedef signed char GLbyte;
typedef short GLshort;
typedef unsigned short GLushort;
typedef double GLdouble;
typedef float GLclampf;
typedef double GLclampd;

void glAccum(GLenum, GLfloat) {}
void glActiveTextureARB(GLenum) {}
void glAlphaFunc(GLenum, GLclampf) {}
GLboolean glAreTexturesResident(GLsizei, const GLuint *, GLboolean *) { return GL_FALSE; }
void glBitmap(GLsizei, GLsizei, GLfloat, GLfloat, GLfloat, GLfloat, const GLubyte *) {}
void glBlendColor(GLclampf, GLclampf, GLclampf, GLclampf) {}
void glBlendEquation(GLenum) {}
void glCallLists(GLsizei, GLenum, const GLvoid *) {}
void glClearAccum(GLfloat, GLfloat, GLfloat, GLfloat) {}
void glClearDepth(GLclampd) {}
void glClearIndex(GLfloat) {}
void glClearStencil(GLint) {}
void glClipPlane(GLenum, const GLdouble *) {}
void glColor3bv(const GLbyte *) {}
void glColor3dv(const GLdouble *) {}
void glColor3fv(const GLfloat *) {}
void glColor3iv(const GLint *) {}
void glColor3sv(const GLshort *) {}
void glColor3ubv(const GLubyte *) {}
void glColor3uiv(const GLuint *) {}
void glColor3usv(const GLushort *) {}
void glColor4bv(const GLbyte *) {}
void glColor4dv(const GLdouble *) {}
void glColor4fv(const GLfloat *) {}
void glColor4iv(const GLint *) {}
void glColor4sv(const GLshort *) {}
void glColor4ubv(const GLubyte *) {}
void glColor4uiv(const GLuint *) {}
void glColor4usv(const GLushort *) {}
void glColorMask(GLboolean, GLboolean, GLboolean, GLboolean) {}
void glColorMaterial(GLenum, GLenum) {}
void glColorPointer(GLint, GLenum, GLsizei, const GLvoid *) {}
void glColorSubTable(GLenum, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glColorTable(GLenum, GLenum, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glColorTableParameterfv(GLenum, GLenum, const GLfloat *) {}
void glColorTableParameteriv(GLenum, GLenum, const GLint *) {}
void glConvolutionFilter1D(GLenum, GLenum, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glConvolutionFilter2D(GLenum, GLenum, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glConvolutionParameterf(GLenum, GLenum, GLfloat) {}
void glConvolutionParameterfv(GLenum, GLenum, const GLfloat *) {}
void glConvolutionParameteri(GLenum, GLenum, GLint) {}
void glConvolutionParameteriv(GLenum, GLenum, const GLint *) {}
void glCopyColorSubTable(GLenum, GLsizei, GLint, GLint, GLsizei) {}
void glCopyColorTable(GLenum, GLenum, GLint, GLint, GLsizei) {}
void glCopyConvolutionFilter1D(GLenum, GLenum, GLint, GLint, GLsizei) {}
void glCopyConvolutionFilter2D(GLenum, GLenum, GLint, GLint, GLsizei, GLsizei) {}
void glCopyPixels(GLint, GLint, GLsizei, GLsizei, GLenum) {}
void glCopyTexImage1D(GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLint) {}
void glCopyTexImage2D(GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint) {}
void glCopyTexSubImage1D(GLenum, GLint, GLint, GLint, GLint, GLsizei) {}
void glCopyTexSubImage2D(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei) {}
void glCopyTexSubImage3D(GLenum, GLint, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei) {}
void glDepthMask(GLboolean) {}
void glDepthRange(GLclampd, GLclampd) {}
void glDisableClientState(GLenum) {}
void glDrawPixels(GLsizei, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glEdgeFlagPointer(GLsizei, const GLvoid *) {}
void glEdgeFlagv(const GLboolean *) {}
void glEnableClientState(GLenum) {}
void glEvalCoord1dv(const GLdouble *) {}
void glEvalCoord1fv(const GLfloat *) {}
void glEvalCoord2dv(const GLdouble *) {}
void glEvalCoord2fv(const GLfloat *) {}
void glEvalMesh1(GLenum, GLint, GLint) {}
void glEvalMesh2(GLenum, GLint, GLint, GLint, GLint) {}
void glEvalPoint1(GLint) {}
void glEvalPoint2(GLint, GLint) {}
void glFeedbackBuffer(GLsizei, GLenum, GLfloat *) {}
void glFogf(GLenum, GLfloat) {}
void glFogfv(GLenum, const GLfloat *) {}
void glFogi(GLenum, GLint) {}
void glFogiv(GLenum, const GLint *) {}
void glGetBooleanv(GLenum, GLboolean *) {}
void glGetClipPlane(GLenum, GLdouble *) {}
void glGetColorTable(GLenum, GLenum, GLenum, GLvoid *) {}
void glGetColorTableParameterfv(GLenum, GLenum, GLfloat *) {}
void glGetColorTableParameteriv(GLenum, GLenum, GLint *) {}
void glGetConvolutionFilter(GLenum, GLenum, GLenum, GLvoid *) {}
void glGetConvolutionParameterfv(GLenum, GLenum, GLfloat *) {}
void glGetConvolutionParameteriv(GLenum, GLenum, GLint *) {}
void glGetDoublev(GLenum, GLdouble *) {}
void glGetFloatv(GLenum, GLfloat *) {}
void glGetHistogram(GLenum, GLboolean, GLenum, GLenum, GLvoid *) {}
void glGetHistogramParameterfv(GLenum, GLenum, GLfloat *) {}
void glGetHistogramParameteriv(GLenum, GLenum, GLint *) {}
void glGetLightfv(GLenum, GLenum, GLfloat *) {}
void glGetLightiv(GLenum, GLenum, GLint *) {}
void glGetMapdv(GLenum, GLenum, GLdouble *) {}
void glGetMapfv(GLenum, GLenum, GLfloat *) {}
void glGetMapiv(GLenum, GLenum, GLint *) {}
void glGetMaterialfv(GLenum, GLenum, GLfloat *) {}
void glGetMaterialiv(GLenum, GLenum, GLint *) {}
void glGetMinmax(GLenum, GLboolean, GLenum, GLenum, GLvoid *) {}
void glGetMinmaxParameterfv(GLenum, GLenum, GLfloat *) {}
void glGetMinmaxParameteriv(GLenum, GLenum, GLint *) {}
void glGetPixelMapfv(GLenum, GLfloat *) {}
void glGetPixelMapuiv(GLenum, GLuint *) {}
void glGetPixelMapusv(GLenum, GLushort *) {}
void glGetPolygonStipple(GLubyte *) {}
void glGetSeparableFilter(GLenum, GLenum, GLenum, GLvoid *, GLvoid *, GLvoid *) {}
void glGetTexEnvfv(GLenum, GLenum, GLfloat *) {}
void glGetTexEnviv(GLenum, GLenum, GLint *) {}
void glGetTexGendv(GLenum, GLenum, GLdouble *) {}
void glGetTexGenfv(GLenum, GLenum, GLfloat *) {}
void glGetTexGeniv(GLenum, GLenum, GLint *) {}
void glGetTexImage(GLenum, GLint, GLenum, GLenum, GLvoid *) {}
void glGetTexLevelParameterfv(GLenum, GLint, GLenum, GLfloat *) {}
void glGetTexLevelParameteriv(GLenum, GLint, GLenum, GLint *) {}
void glGetTexParameterfv(GLenum, GLenum, GLfloat *) {}
void glGetTexParameteriv(GLenum, GLenum, GLint *) {}
void glHint(GLenum, GLenum) {}
void glHistogram(GLenum, GLsizei, GLenum, GLboolean) {}
void glIndexMask(GLuint) {}
void glIndexPointer(GLenum, GLsizei, const GLvoid *) {}
void glIndexdv(const GLdouble *) {}
void glIndexfv(const GLfloat *) {}
void glIndexiv(const GLint *) {}
void glIndexsv(const GLshort *) {}
void glIndexubv(const GLubyte *) {}
void glInitNames(void) {}
GLboolean glIsEnabled(GLenum) { return GL_FALSE; }
GLboolean glIsList(GLuint) { return GL_FALSE; }
GLboolean glIsTexture(GLuint) { return GL_FALSE; }
void glLightModelf(GLenum, GLfloat) {}
void glLightModelfv(GLenum, const GLfloat *) {}
void glLightModeli(GLenum, GLint) {}
void glLightModeliv(GLenum, const GLint *) {}
void glLightf(GLenum, GLenum, GLfloat) {}
void glLighti(GLenum, GLenum, GLint) {}
void glLightiv(GLenum, GLenum, const GLint *) {}
void glLineStipple(GLint, GLushort) {}
void glLineWidth(GLfloat) {}
void glListBase(GLuint) {}
void glLoadMatrixd(const GLdouble *) {}
void glLoadMatrixf(const GLfloat *) {}
void glLoadName(GLuint) {}
void glLogicOp(GLenum) {}
void glMap1d(GLenum, GLdouble, GLdouble, GLint, GLint, const GLdouble *) {}
void glMap1f(GLenum, GLfloat, GLfloat, GLint, GLint, const GLfloat *) {}
void glMap2d(GLenum, GLdouble, GLdouble, GLint, GLint, GLdouble, GLdouble, GLint, GLint, const GLdouble *) {}
void glMap2f(GLenum, GLfloat, GLfloat, GLint, GLint, GLfloat, GLfloat, GLint, GLint, const GLfloat *) {}
void glMapGrid1d(GLint, GLdouble, GLdouble) {}
void glMapGrid1f(GLint, GLfloat, GLfloat) {}
void glMapGrid2d(GLint, GLdouble, GLdouble, GLint, GLdouble, GLdouble) {}
void glMapGrid2f(GLint, GLfloat, GLfloat, GLint, GLfloat, GLfloat) {}
void glMaterialf(GLenum, GLenum, GLfloat) {}
void glMateriali(GLenum, GLenum, GLint) {}
void glMaterialiv(GLenum, GLenum, const GLint *) {}
void glMinmax(GLenum, GLenum, GLboolean) {}
void glMultMatrixd(const GLdouble *) {}
void glMultMatrixf(const GLfloat *) {}
void glMultiTexCoord1dvARB(GLenum, const GLdouble *) {}
void glMultiTexCoord1fvARB(GLenum, const GLfloat *) {}
void glMultiTexCoord1ivARB(GLenum, const GLint *) {}
void glMultiTexCoord1svARB(GLenum, const GLshort *) {}
void glMultiTexCoord2dvARB(GLenum, const GLdouble *) {}
void glMultiTexCoord2fvARB(GLenum, const GLfloat *) {}
void glMultiTexCoord2ivARB(GLenum, const GLint *) {}
void glMultiTexCoord2svARB(GLenum, const GLshort *) {}
void glMultiTexCoord3dvARB(GLenum, const GLdouble *) {}
void glMultiTexCoord3fvARB(GLenum, const GLfloat *) {}
void glMultiTexCoord3ivARB(GLenum, const GLint *) {}
void glMultiTexCoord3svARB(GLenum, const GLshort *) {}
void glMultiTexCoord4dvARB(GLenum, const GLdouble *) {}
void glMultiTexCoord4fvARB(GLenum, const GLfloat *) {}
void glMultiTexCoord4ivARB(GLenum, const GLint *) {}
void glMultiTexCoord4svARB(GLenum, const GLshort *) {}
void glNormal3bv(const GLbyte *) {}
void glNormal3dv(const GLdouble *) {}
void glNormal3fv(const GLfloat *) {}
void glNormal3iv(const GLint *) {}
void glNormal3sv(const GLshort *) {}
void glNormalPointer(GLenum, GLsizei, const GLvoid *) {}
void glOrtho(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble) {}
void glPassThrough(GLfloat) {}
void glPixelMapfv(GLenum, GLsizei, const GLfloat *) {}
void glPixelMapuiv(GLenum, GLsizei, const GLuint *) {}
void glPixelMapusv(GLenum, GLsizei, const GLushort *) {}
void glPixelStoref(GLenum, GLfloat) {}
void glPixelStorei(GLenum, GLint) {}
void glPixelTransferf(GLenum, GLfloat) {}
void glPixelTransferi(GLenum, GLint) {}
void glPixelZoom(GLfloat, GLfloat) {}
void glPointSize(GLfloat) {}
void glPolygonMode(GLenum, GLenum) {}
void glPolygonOffset(GLfloat, GLfloat) {}
void glPolygonStipple(const GLubyte *) {}
void glPopAttrib(void) {}
void glPopName(void) {}
void glPrioritizeTextures(GLsizei, const GLuint *, const GLclampf *) {}
void glPushAttrib(GLbitfield) {}
void glPushName(GLuint) {}
void glRasterPos2dv(const GLdouble *) {}
void glRasterPos2fv(const GLfloat *) {}
void glRasterPos2iv(const GLint *) {}
void glRasterPos2sv(const GLshort *) {}
void glRasterPos3dv(const GLdouble *) {}
void glRasterPos3fv(const GLfloat *) {}
void glRasterPos3iv(const GLint *) {}
void glRasterPos3sv(const GLshort *) {}
void glRasterPos4dv(const GLdouble *) {}
void glRasterPos4fv(const GLfloat *) {}
void glRasterPos4iv(const GLint *) {}
void glRasterPos4sv(const GLshort *) {}
void glReadBuffer(GLenum) {}
void glReadPixels(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *) {}
void glRectdv(const GLdouble *, const GLdouble *) {}
void glRectfv(const GLfloat *, const GLfloat *) {}
void glRectiv(const GLint *, const GLint *) {}
void glRectsv(const GLshort *, const GLshort *) {}
GLint glRenderMode(GLenum) { return 0; }
void glResetHistogram(GLenum) {}
void glResetMinmax(GLenum) {}
void glRotated(GLdouble, GLdouble, GLdouble, GLdouble) {}
void glScaled(GLdouble, GLdouble, GLdouble) {}
void glScalef(GLfloat, GLfloat, GLfloat) {}
void glSelectBuffer(GLsizei, GLuint *) {}
void glSeparableFilter2D(GLenum, GLenum, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *, const GLvoid *) {}
void glStencilFunc(GLenum, GLint, GLuint) {}
void glStencilMask(GLuint) {}
void glStencilOp(GLenum, GLenum, GLenum) {}
void glTexCoord1dv(const GLdouble *) {}
void glTexCoord1fv(const GLfloat *) {}
void glTexCoord1iv(const GLint *) {}
void glTexCoord1sv(const GLshort *) {}
void glTexCoord2dv(const GLdouble *) {}
void glTexCoord2fv(const GLfloat *) {}
void glTexCoord2iv(const GLint *) {}
void glTexCoord2sv(const GLshort *) {}
void glTexCoord3dv(const GLdouble *) {}
void glTexCoord3fv(const GLfloat *) {}
void glTexCoord3iv(const GLint *) {}
void glTexCoord3sv(const GLshort *) {}
void glTexCoord4dv(const GLdouble *) {}
void glTexCoord4fv(const GLfloat *) {}
void glTexCoord4iv(const GLint *) {}
void glTexCoord4sv(const GLshort *) {}
void glTexCoordPointer(GLint, GLenum, GLsizei, const GLvoid *) {}
void glTexEnvf(GLenum, GLenum, GLfloat) {}
void glTexEnvfv(GLenum, GLenum, const GLfloat *) {}
void glTexEnvi(GLenum, GLenum, GLint) {}
void glTexEnviv(GLenum, GLenum, const GLint *) {}
void glTexGend(GLenum, GLenum, GLdouble) {}
void glTexGendv(GLenum, GLenum, const GLdouble *) {}
void glTexGenf(GLenum, GLenum, GLfloat) {}
void glTexGenfv(GLenum, GLenum, const GLfloat *) {}
void glTexGeni(GLenum, GLenum, GLint) {}
void glTexGeniv(GLenum, GLenum, const GLint *) {}
void glTexImage1D(GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const GLvoid *) {}
void glTexImage3D(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *) {}
void glTexParameterf(GLenum, GLenum, GLfloat) {}
void glTexParameterfv(GLenum, GLenum, const GLfloat *) {}
void glTexParameteriv(GLenum, GLenum, const GLint *) {}
void glTexSubImage1D(GLenum, GLint, GLint, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glTexSubImage3D(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *) {}
void glVertex2dv(const GLdouble *) {}
void glVertex2fv(const GLfloat *) {}
void glVertex2iv(const GLint *) {}
void glVertex2sv(const GLshort *) {}
void glVertex3dv(const GLdouble *) {}
void glVertex3fv(const GLfloat *) {}
void glVertex3iv(const GLint *) {}
void glVertex3sv(const GLshort *) {}
void glVertex4dv(const GLdouble *) {}
void glVertex4fv(const GLfloat *) {}
void glVertex4iv(const GLint *) {}
void glVertex4sv(const GLshort *) {}
void glVertexPointer(GLint, GLenum, GLsizei, const GLvoid *) {}

} // extern "C"
