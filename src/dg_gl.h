// dgcore – schmale OpenGL-ES-3.0-Schicht (dg_gpu.c lädt die Funktionen zur Laufzeit über SDL_GL_GetProcAddress).
// Keine System-Header und kein Linken gegen libGLESv2: dasselbe Binary läuft mit GPU (ROCKNIX/Panfrost, Desktop) und ohne
// (Miyoo, Web). Nur, was die Engine wirklich braucht; Werte aus der Khronos-Registry (gl3.h).
#pragma once
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define DG_GLAPI __stdcall
#else
#define DG_GLAPI
#endif

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;
typedef unsigned char GLubyte;
typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;
typedef uint64_t GLuint64;
typedef struct __GLsync *GLsync;

#define GL_NO_ERROR 0
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_POINTS 0x0000
#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_NEVER 0x0200
#define GL_LESS 0x0201
#define GL_LEQUAL 0x0203
#define GL_ALWAYS 0x0207
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_COLOR 0x0306
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_ONE 1
#define GL_ZERO 0
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_2D_ARRAY 0x8C1A
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_HALF_FLOAT 0x140B
#define GL_RED 0x1903
#define GL_RG 0x8227
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_R8 0x8229
#define GL_RG8 0x822B
#define GL_RGBA8 0x8058
#define GL_R16F 0x822D
#define GL_R32F 0x822E
#define GL_RGBA16F 0x881A
#define GL_RGBA32F 0x8814
#define GL_DEPTH_COMPONENT 0x1902
#define GL_DEPTH_COMPONENT16 0x81A5
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#define GL_LINEAR_MIPMAP_NEAREST 0x2701
#define GL_NEAREST_MIPMAP_LINEAR 0x2702
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_TEXTURE_BASE_LEVEL 0x813C
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#define GL_REPEAT 0x2901
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE0 0x84C0
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_STREAM_DRAW 0x88E0
#define GL_STREAM_READ 0x88E1
#define GL_MAP_READ_BIT 0x0001
#define GL_MAP_WRITE_BIT 0x0002
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_COLOR_ATTACHMENT1 0x8CE1
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
#define GL_TIMEOUT_EXPIRED 0x911B
#define GL_ALREADY_SIGNALED 0x911A
#define GL_CONDITION_SATISFIED 0x911C
#define GL_NUM_EXTENSIONS 0x821D
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_BYTE 0x1400
#define GL_DYNAMIC_COPY 0x88EA

// X-Makro: Rückgabetyp, Name, Parameterliste
#define DG_GL_FUNCS(X)                                                                                                    \
    X(const GLubyte *, glGetString, (GLenum name))                                                                       \
    X(const GLubyte *, glGetStringi, (GLenum name, GLuint index))                                                        \
    X(GLenum, glGetError, (void))                                                                                         \
    X(void, glGetIntegerv, (GLenum pname, GLint *data))                                                                   \
    X(void, glGetFloatv, (GLenum pname, GLfloat *data))                                                                   \
    X(void, glViewport, (GLint x, GLint y, GLsizei w, GLsizei h))                                                         \
    X(void, glScissor, (GLint x, GLint y, GLsizei w, GLsizei h))                                                          \
    X(void, glClearColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a))                                                   \
    X(void, glClearDepthf, (GLfloat d))                                                                                   \
    X(void, glClear, (GLbitfield mask))                                                                                   \
    X(void, glEnable, (GLenum cap))                                                                                       \
    X(void, glDisable, (GLenum cap))                                                                                      \
    X(void, glDepthFunc, (GLenum func))                                                                                   \
    X(void, glDepthMask, (GLboolean flag))                                                                                \
    X(void, glColorMask, (GLboolean r, GLboolean g, GLboolean b, GLboolean a))                                            \
    X(void, glCullFace, (GLenum mode))                                                                                    \
    X(void, glFrontFace, (GLenum mode))                                                                                   \
    X(void, glBlendFunc, (GLenum s, GLenum d))                                                                            \
    X(void, glBlendEquation, (GLenum mode))                                                                               \
    X(void, glPixelStorei, (GLenum pname, GLint param))                                                                   \
    X(void, glGenTextures, (GLsizei n, GLuint *t))                                                                        \
    X(void, glDeleteTextures, (GLsizei n, const GLuint *t))                                                               \
    X(void, glBindTexture, (GLenum target, GLuint t))                                                                     \
    X(void, glActiveTexture, (GLenum unit))                                                                               \
    X(void, glTexParameteri, (GLenum target, GLenum pname, GLint param))                                                  \
    X(void, glTexParameterf, (GLenum target, GLenum pname, GLfloat param))                                                \
    X(void, glTexImage2D, (GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt,         \
                           GLenum type, const void *px))                                                                  \
    X(void, glTexSubImage2D, (GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, \
                              const void *px))                                                                            \
    X(void, glTexImage3D, (GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLsizei d, GLint border,          \
                           GLenum fmt, GLenum type, const void *px))                                                      \
    X(void, glTexSubImage3D, (GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,      \
                              GLenum fmt, GLenum type, const void *px))                                                   \
    X(void, glGenerateMipmap, (GLenum target))                                                                            \
    X(void, glCopyTexSubImage2D, (GLenum target, GLint level, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h)) \
    X(void, glGenBuffers, (GLsizei n, GLuint *b))                                                                         \
    X(void, glDeleteBuffers, (GLsizei n, const GLuint *b))                                                                \
    X(void, glBindBuffer, (GLenum target, GLuint b))                                                                      \
    X(void, glBufferData, (GLenum target, GLsizeiptr size, const void *data, GLenum usage))                               \
    X(void, glBufferSubData, (GLenum target, GLintptr off, GLsizeiptr size, const void *data))                            \
    X(void *, glMapBufferRange, (GLenum target, GLintptr off, GLsizeiptr len, GLbitfield access))                         \
    X(GLboolean, glUnmapBuffer, (GLenum target))                                                                          \
    X(void, glGenVertexArrays, (GLsizei n, GLuint *a))                                                                    \
    X(void, glDeleteVertexArrays, (GLsizei n, const GLuint *a))                                                           \
    X(void, glBindVertexArray, (GLuint a))                                                                                \
    X(void, glEnableVertexAttribArray, (GLuint i))                                                                        \
    X(void, glVertexAttribPointer, (GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *p))     \
    X(void, glVertexAttribDivisor, (GLuint i, GLuint div))                                                                \
    X(GLuint, glCreateShader, (GLenum type))                                                                              \
    X(void, glShaderSource, (GLuint s, GLsizei n, const GLchar *const *src, const GLint *len))                            \
    X(void, glCompileShader, (GLuint s))                                                                                  \
    X(void, glGetShaderiv, (GLuint s, GLenum pname, GLint *v))                                                            \
    X(void, glGetShaderInfoLog, (GLuint s, GLsizei max, GLsizei *len, GLchar *log))                                       \
    X(void, glDeleteShader, (GLuint s))                                                                                   \
    X(GLuint, glCreateProgram, (void))                                                                                    \
    X(void, glAttachShader, (GLuint p, GLuint s))                                                                         \
    X(void, glBindAttribLocation, (GLuint p, GLuint i, const GLchar *name))                                               \
    X(void, glLinkProgram, (GLuint p))                                                                                    \
    X(void, glGetProgramiv, (GLuint p, GLenum pname, GLint *v))                                                           \
    X(void, glGetProgramInfoLog, (GLuint p, GLsizei max, GLsizei *len, GLchar *log))                                      \
    X(void, glDeleteProgram, (GLuint p))                                                                                  \
    X(void, glUseProgram, (GLuint p))                                                                                     \
    X(GLint, glGetUniformLocation, (GLuint p, const GLchar *name))                                                        \
    X(void, glUniform1i, (GLint loc, GLint v))                                                                            \
    X(void, glUniform1f, (GLint loc, GLfloat v))                                                                          \
    X(void, glUniform2f, (GLint loc, GLfloat a, GLfloat b))                                                               \
    X(void, glUniform3f, (GLint loc, GLfloat a, GLfloat b, GLfloat c))                                                    \
    X(void, glUniform4f, (GLint loc, GLfloat a, GLfloat b, GLfloat c, GLfloat d))                                         \
    X(void, glUniform1fv, (GLint loc, GLsizei n, const GLfloat *v))                                                       \
    X(void, glUniform3fv, (GLint loc, GLsizei n, const GLfloat *v))                                                       \
    X(void, glUniform4fv, (GLint loc, GLsizei n, const GLfloat *v))                                                        X(void, glUniformMatrix4fv, (GLint loc, GLsizei n, GLboolean tr, const GLfloat *v))                                       X(void, glPolygonOffset, (GLfloat factor, GLfloat units))                                                             \
    X(void, glDrawArrays, (GLenum mode, GLint first, GLsizei n))                                                          \
    X(void, glDrawElements, (GLenum mode, GLsizei n, GLenum type, const void *idx))                                       \
    X(void, glDrawElementsInstanced, (GLenum mode, GLsizei n, GLenum type, const void *idx, GLsizei inst))                \
    X(void, glGenFramebuffers, (GLsizei n, GLuint *f))                                                                    \
    X(void, glDeleteFramebuffers, (GLsizei n, const GLuint *f))                                                           \
    X(void, glBindFramebuffer, (GLenum target, GLuint f))                                                                 \
    X(void, glFramebufferTexture2D, (GLenum target, GLenum att, GLenum textarget, GLuint t, GLint level))                 \
    X(void, glFramebufferRenderbuffer, (GLenum target, GLenum att, GLenum rbtarget, GLuint rb))                           \
    X(GLenum, glCheckFramebufferStatus, (GLenum target))                                                                  \
    X(void, glGenRenderbuffers, (GLsizei n, GLuint *r))                                                                   \
    X(void, glDeleteRenderbuffers, (GLsizei n, const GLuint *r))                                                          \
    X(void, glBindRenderbuffer, (GLenum target, GLuint r))                                                                \
    X(void, glRenderbufferStorage, (GLenum target, GLenum ifmt, GLsizei w, GLsizei h))                                    \
    X(void, glDrawBuffers, (GLsizei n, const GLenum *bufs))                                                               \
    X(void, glReadBuffer, (GLenum src))                                                                                   \
    X(void, glReadPixels, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *px))                    \
    X(void, glInvalidateFramebuffer, (GLenum target, GLsizei n, const GLenum *atts))                                      \
    X(void, glFinish, (void))                                                                                             \
    X(void, glFlush, (void))                                                                                              \
    X(GLsync, glFenceSync, (GLenum cond, GLbitfield flags))                                                               \
    X(GLenum, glClientWaitSync, (GLsync s, GLbitfield flags, GLuint64 timeout))                                           \
    X(void, glDeleteSync, (GLsync s))

#define DG_GL_DECLARE(ret, name, args) ret(DG_GLAPI *name) args;
typedef struct { DG_GL_FUNCS(DG_GL_DECLARE) } dg_gl_api;
#undef DG_GL_DECLARE

extern dg_gl_api dg_gl;   // gefüllt von dg_gpu_init; Aufrufe als dg_gl.glClear(…)
