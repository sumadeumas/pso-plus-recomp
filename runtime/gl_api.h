/* The GLES2-level subset of OpenGL the renderer uses.
 * Windows host: desktop GL through WGL, post-1.1 entry points loaded at run time.
 * PS4: GLES2 (Piglet). */
#pragma once

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <stddef.h>

typedef char GLchar;
typedef ptrdiff_t GLsizeiptr;

#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_TEXTURE0 0x84C0
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_MIRRORED_REPEAT 0x8370
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_ARRAY_BUFFER 0x8892
#define GL_STREAM_DRAW 0x88E0
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_DEPTH_COMPONENT16 0x81A5

#define GL_API_FUNCS(X) \
    X(GLuint, glCreateShader, (GLenum type)) \
    X(void, glShaderSource, (GLuint sh, GLsizei n, const GLchar *const *src, const GLint *len)) \
    X(void, glCompileShader, (GLuint sh)) \
    X(void, glGetShaderiv, (GLuint sh, GLenum pname, GLint *out)) \
    X(void, glGetShaderInfoLog, (GLuint sh, GLsizei cap, GLsizei *len, GLchar *log)) \
    X(GLuint, glCreateProgram, (void)) \
    X(void, glAttachShader, (GLuint prog, GLuint sh)) \
    X(void, glBindAttribLocation, (GLuint prog, GLuint idx, const GLchar *name)) \
    X(void, glLinkProgram, (GLuint prog)) \
    X(void, glGetProgramiv, (GLuint prog, GLenum pname, GLint *out)) \
    X(void, glGetProgramInfoLog, (GLuint prog, GLsizei cap, GLsizei *len, GLchar *log)) \
    X(void, glUseProgram, (GLuint prog)) \
    X(GLint, glGetUniformLocation, (GLuint prog, const GLchar *name)) \
    X(void, glUniform1i, (GLint loc, GLint v)) \
    X(void, glUniform1f, (GLint loc, GLfloat v)) \
    X(void, glUniform4f, (GLint loc, GLfloat a, GLfloat b, GLfloat c, GLfloat d)) \
    X(void, glUniform4fv, (GLint loc, GLsizei n, const GLfloat *v)) \
    X(void, glVertexAttribPointer, (GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *p)) \
    X(void, glEnableVertexAttribArray, (GLuint idx)) \
    X(void, glDisableVertexAttribArray, (GLuint idx)) \
    X(void, glActiveTexture, (GLenum unit)) \
    X(void, glBlendEquation, (GLenum mode)) \
    X(void, glGenFramebuffers, (GLsizei n, GLuint *ids)) \
    X(void, glBindFramebuffer, (GLenum target, GLuint fb)) \
    X(void, glFramebufferTexture2D, (GLenum target, GLenum attachment, GLenum textarget, GLuint tex, GLint level)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum target)) \
    X(void, glGenRenderbuffers, (GLsizei n, GLuint *ids)) \
    X(void, glBindRenderbuffer, (GLenum target, GLuint rb)) \
    X(void, glRenderbufferStorage, (GLenum target, GLenum format, GLsizei w, GLsizei h)) \
    X(void, glFramebufferRenderbuffer, (GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb)) \
    X(void, glDeleteFramebuffers, (GLsizei n, const GLuint *ids)) \
    X(void, glDeleteRenderbuffers, (GLsizei n, const GLuint *ids)) \
    X(void, glGenBuffers, (GLsizei n, GLuint *ids)) \
    X(void, glBindBuffer, (GLenum target, GLuint buf)) \
    X(void, glBufferData, (GLenum target, GLsizeiptr size, const void *data, GLenum usage))

#define GL_API_DECL(ret, name, args) extern ret (APIENTRY *name) args;
GL_API_FUNCS(GL_API_DECL)
#undef GL_API_DECL

#elif defined(__PS4__)
/* PS4: every entry point is looked up in the Piglet module the platform layer loaded (platform_ps4.c),
 * not bound at link time -- a link-time import can end up in a different copy of the library. */
#include <GLES2/gl2.h>
#define PS4_GL_FUNCS(X) \
    X(glActiveTexture) X(glAttachShader) X(glBindAttribLocation) X(glBindTexture) \
    X(glBlendEquation) X(glBlendFunc) X(glClear) X(glClearColor) \
    X(glColorMask) X(glCompileShader) X(glCopyTexImage2D) X(glCreateProgram) \
    X(glCreateShader) X(glCullFace) X(glDeleteTextures) X(glDepthFunc) \
    X(glDepthMask) X(glDepthRangef) X(glDisable) X(glDisableVertexAttribArray) \
    X(glDrawArrays) X(glDrawElements) X(glEnable) X(glEnableVertexAttribArray) \
    X(glFrontFace) X(glGenTextures) X(glGetProgramInfoLog) X(glGetProgramiv) \
    X(glGetShaderInfoLog) X(glGetShaderiv) X(glGetUniformLocation) X(glLinkProgram) \
    X(glPixelStorei) X(glReadPixels) X(glScissor) X(glShaderSource) \
    X(glTexImage2D) X(glTexParameteri) X(glUniform1i) X(glUniform1f) \
    X(glUniform4f) X(glUniform4fv) X(glUseProgram) X(glVertexAttribPointer) \
    X(glViewport) X(glGetString) X(glGetError) X(glFinish) \
    X(glGenFramebuffers) X(glBindFramebuffer) X(glFramebufferTexture2D) X(glCheckFramebufferStatus) X(glGenRenderbuffers) \
    X(glBindRenderbuffer) X(glRenderbufferStorage) X(glFramebufferRenderbuffer) X(glDeleteFramebuffers) X(glDeleteRenderbuffers) X(glGenBuffers) X(glBindBuffer) X(glBufferData)
#define PS4_GL_DECL(name) extern __typeof__(&name) ps4_##name;
PS4_GL_FUNCS(PS4_GL_DECL)
#undef PS4_GL_DECL
#ifndef GL_API_NO_REMAP
#define glActiveTexture ps4_glActiveTexture
#define glAttachShader ps4_glAttachShader
#define glBindAttribLocation ps4_glBindAttribLocation
#define glBindTexture ps4_glBindTexture
#define glBlendEquation ps4_glBlendEquation
#define glBlendFunc ps4_glBlendFunc
#define glClear ps4_glClear
#define glClearColor ps4_glClearColor
#define glColorMask ps4_glColorMask
#define glCompileShader ps4_glCompileShader
#define glCopyTexImage2D ps4_glCopyTexImage2D
#define glCreateProgram ps4_glCreateProgram
#define glCreateShader ps4_glCreateShader
#define glCullFace ps4_glCullFace
#define glDeleteTextures ps4_glDeleteTextures
#define glDepthFunc ps4_glDepthFunc
#define glDepthMask ps4_glDepthMask
#define glDepthRangef ps4_glDepthRangef
#define glDisable ps4_glDisable
#define glDisableVertexAttribArray ps4_glDisableVertexAttribArray
#define glDrawArrays ps4_glDrawArrays
#define glDrawElements ps4_glDrawElements
#define glEnable ps4_glEnable
#define glEnableVertexAttribArray ps4_glEnableVertexAttribArray
#define glFrontFace ps4_glFrontFace
#define glGenTextures ps4_glGenTextures
#define glGetProgramInfoLog ps4_glGetProgramInfoLog
#define glGetProgramiv ps4_glGetProgramiv
#define glGetShaderInfoLog ps4_glGetShaderInfoLog
#define glGetShaderiv ps4_glGetShaderiv
#define glGetUniformLocation ps4_glGetUniformLocation
#define glLinkProgram ps4_glLinkProgram
#define glPixelStorei ps4_glPixelStorei
#define glReadPixels ps4_glReadPixels
#define glScissor ps4_glScissor
#define glShaderSource ps4_glShaderSource
#define glTexImage2D ps4_glTexImage2D
#define glTexParameteri ps4_glTexParameteri
#define glUniform1i ps4_glUniform1i
#define glUniform1f ps4_glUniform1f
#define glUniform4f ps4_glUniform4f
#define glUniform4fv ps4_glUniform4fv
#define glUseProgram ps4_glUseProgram
#define glVertexAttribPointer ps4_glVertexAttribPointer
#define glViewport ps4_glViewport
#define glGetString ps4_glGetString
#define glGetError ps4_glGetError
#define glFinish ps4_glFinish
#define glGenFramebuffers ps4_glGenFramebuffers
#define glBindFramebuffer ps4_glBindFramebuffer
#define glFramebufferTexture2D ps4_glFramebufferTexture2D
#define glCheckFramebufferStatus ps4_glCheckFramebufferStatus
#define glGenRenderbuffers ps4_glGenRenderbuffers
#define glBindRenderbuffer ps4_glBindRenderbuffer
#define glRenderbufferStorage ps4_glRenderbufferStorage
#define glFramebufferRenderbuffer ps4_glFramebufferRenderbuffer
#define glDeleteFramebuffers ps4_glDeleteFramebuffers
#define glDeleteRenderbuffers ps4_glDeleteRenderbuffers
#define glGenBuffers ps4_glGenBuffers
#define glBindBuffer ps4_glBindBuffer
#define glBufferData ps4_glBufferData
#define glDepthRange ps4_glDepthRangef
#endif
#else
#include <GLES2/gl2.h>
#define glDepthRange glDepthRangef
#endif

#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24 0x81A6 /* GL_DEPTH_COMPONENT24_OES on GLES2 */
#endif

/* platform */
int rt_gl_init(int width, int height); /* create the window/surface and context; 0 on failure */
/* Hand the GL context to another thread: rt_gl_release on the thread that has it, then
 * rt_gl_acquire on the one that takes it (gx_thread.c).  0 on failure. */
int rt_gl_release(void);
int rt_gl_acquire(void);
void rt_gl_swap(void);                 /* present and pump window events */
void rt_gl_size(int *width, int *height);          /* size the game is rendered at */
void rt_gl_surface_size(int *width, int *height);  /* size of the window or screen it is shown on */
