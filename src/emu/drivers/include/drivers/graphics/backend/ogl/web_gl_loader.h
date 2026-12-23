// SPDX-License-Identifier: GPL-3.0-or-later
// WebGL2 / GLES3 shim standing in for <glad/glad.h> on Emscripten builds,
// mirroring ios_gl_loader.h so the OGL backend compiles directly against
// Emscripten's GLES3 headers without building glad.

#pragma once

#include <common/platform.h>

#if !EKA2L1_PLATFORM(WEB)
#error "web_gl_loader.h is Web-only; desktop and Android still use <glad/glad.h>."
#endif

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

// glad function-table fall-throughs.
#define glad_glGetError glGetError
#define glad_glLineWidth glLineWidth

typedef void (*GLADloadproc)(const char *);
inline int gladLoadGL(void) { return 1; }
inline int gladLoadGLES2Loader(GLADloadproc) { return 1; }
inline void glad_set_post_callback(void (*)(const char *, void *, int, ...)) {}

// Desktop / GLES3-only enums referenced by translation tables.
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

#ifndef GL_BGR
#define GL_BGR GL_RGB
#endif

#ifndef GL_LINE_SMOOTH
#define GL_LINE_SMOOTH 0x0B20
#endif

#ifndef GL_MULTISAMPLE
#define GL_MULTISAMPLE 0x809D
#endif

#ifndef GL_SAMPLE_ALPHA_TO_ONE
#define GL_SAMPLE_ALPHA_TO_ONE 0x809F
#endif

#ifndef GL_TEXTURE_1D
#define GL_TEXTURE_1D 0x0DE0
#endif

#ifndef GL_TEXTURE_BINDING_1D
#define GL_TEXTURE_BINDING_1D 0x8068
#endif

#ifndef GL_SAMPLER_1D
#define GL_SAMPLER_1D 0x8B5D
#endif

#ifndef GL_GEOMETRY_SHADER
#define GL_GEOMETRY_SHADER 0x8DD9
#endif

#ifndef GL_TEXTURE_BORDER_COLOR
#define GL_TEXTURE_BORDER_COLOR 0x1004
#endif

#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif

#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

// Desktop-only entry points stubbed inline for WebGL2.
inline void glClearDepth(double depth) { glClearDepthf(static_cast<GLfloat>(depth)); }
inline void glDepthRange(double n, double f) { glDepthRangef(static_cast<GLfloat>(n), static_cast<GLfloat>(f)); }
inline void glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices, GLint /*basevertex*/) {
    glDrawElements(mode, count, type, indices);
}
inline void glDrawBuffer(GLenum buf) {
    const GLenum buffers[1] = { buf };
    glDrawBuffers(1, buffers);
}
inline void glPolygonMode(GLenum, GLenum) {}

inline void glTexImage1D(GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const void *) {}
inline void glTexSubImage1D(GLenum, GLint, GLint, GLsizei, GLenum, GLenum, const void *) {}
inline void glCompressedTexImage1D(GLenum, GLint, GLenum, GLsizei, GLint, GLsizei, const void *) {}
inline void glCompressedTexSubImage1D(GLenum, GLint, GLint, GLsizei, GLenum, GLsizei, const void *) {}
