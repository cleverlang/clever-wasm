/* virgl.wasm in the cleverWASM JIT, its WebGL2 imports on ANGLE. See wasmdroid_virgl.h.
 *
 * The module was built with emscripten for a browser: GL names are small integers (ANGLE's own
 * serve), strings and buffers are in its linear memory, and what WebGL2 lacks (buffer maps,
 * base-vertex draws) was made from JavaScript. Here OpenGL ES has most of it. What stays as in
 * the browser, because virglrenderer was adapted to it: the extension list, the fixed-index
 * primitive restart that is always on, and uniform ranges rounded up to 16 bytes.
 *
 * Commands come from the guest, so every address the module passes is checked against its
 * memory before ANGLE sees it. */
#define _DARWIN_C_SOURCE 1
#include "wasmdroid_virgl.h"
#include "arm64_jit.h"

#include <IOSurface/IOSurfaceRef.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WASM_PAGE 65536u
#define VM_MEM_PAGES 5u
#define VM_MEM_MAX 6u
#define TRAP_HOST 1u /* any nonzero result ends the call */
#define SCRATCH_MAX (256u << 20)

/* ---- GL and EGL, as far as the module uses them ---- */
typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean, GLubyte;
typedef float GLfloat;
typedef char GLchar;
typedef intptr_t GLintptr, GLsizeiptr;
typedef void *GLsync;
typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
typedef int32_t EGLint;

#define GL_FUNCS(X) \
    X(void, ActiveTexture, (GLenum)) \
    X(void, AttachShader, (GLuint, GLuint)) \
    X(void, BeginQuery, (GLenum, GLuint)) \
    X(void, BeginTransformFeedback, (GLenum)) \
    X(void, BindAttribLocation, (GLuint, GLuint, const GLchar *)) \
    X(void, BindBuffer, (GLenum, GLuint)) \
    X(void, BindBufferBase, (GLenum, GLuint, GLuint)) \
    X(void, BindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr)) \
    X(void, BindFramebuffer, (GLenum, GLuint)) \
    X(void, BindRenderbuffer, (GLenum, GLuint)) \
    X(void, BindSampler, (GLuint, GLuint)) \
    X(void, BindTexture, (GLenum, GLuint)) \
    X(void, BindTransformFeedback, (GLenum, GLuint)) \
    X(void, BindVertexArray, (GLuint)) \
    X(void, BlendColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, BlendEquation, (GLenum)) \
    X(void, BlendEquationSeparate, (GLenum, GLenum)) \
    X(void, BlendFunc, (GLenum, GLenum)) \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum)) \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
    X(void, BufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *)) \
    X(GLenum, CheckFramebufferStatus, (GLenum)) \
    X(void, Clear, (GLbitfield)) \
    X(void, ClearBufferfv, (GLenum, GLint, const GLfloat *)) \
    X(void, ClearBufferiv, (GLenum, GLint, const GLint *)) \
    X(void, ClearBufferuiv, (GLenum, GLint, const GLuint *)) \
    X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, ClearDepthf, (GLfloat)) \
    X(void, ClearStencil, (GLint)) \
    X(GLenum, ClientWaitSync, (GLsync, GLbitfield, uint64_t)) \
    X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, CompileShader, (GLuint)) \
    X(void, CompressedTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void *)) \
    X(void, CompressedTexSubImage3D, (GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLsizei, const void *)) \
    X(void, CopyBufferSubData, (GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr)) \
    X(GLuint, CreateProgram, (void)) \
    X(GLuint, CreateShader, (GLenum)) \
    X(void, CullFace, (GLenum)) \
    X(void, DeleteBuffers, (GLsizei, const GLuint *)) \
    X(void, DeleteFramebuffers, (GLsizei, const GLuint *)) \
    X(void, DeleteProgram, (GLuint)) \
    X(void, DeleteQueries, (GLsizei, const GLuint *)) \
    X(void, DeleteRenderbuffers, (GLsizei, const GLuint *)) \
    X(void, DeleteSamplers, (GLsizei, const GLuint *)) \
    X(void, DeleteShader, (GLuint)) \
    X(void, DeleteSync, (GLsync)) \
    X(void, DeleteTextures, (GLsizei, const GLuint *)) \
    X(void, DeleteTransformFeedbacks, (GLsizei, const GLuint *)) \
    X(void, DeleteVertexArrays, (GLsizei, const GLuint *)) \
    X(void, DepthFunc, (GLenum)) \
    X(void, DepthMask, (GLboolean)) \
    X(void, DepthRangef, (GLfloat, GLfloat)) \
    X(void, Disable, (GLenum)) \
    X(void, DisableVertexAttribArray, (GLuint)) \
    X(void, DrawArrays, (GLenum, GLint, GLsizei)) \
    X(void, DrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei)) \
    X(void, DrawBuffers, (GLsizei, const GLenum *)) \
    X(void, DrawElements, (GLenum, GLsizei, GLenum, const void *)) \
    X(void, DrawElementsInstanced, (GLenum, GLsizei, GLenum, const void *, GLsizei)) \
    X(void, DrawRangeElements, (GLenum, GLuint, GLuint, GLsizei, GLenum, const void *)) \
    X(void, Enable, (GLenum)) \
    X(void, EnableVertexAttribArray, (GLuint)) \
    X(void, EndQuery, (GLenum)) \
    X(void, EndTransformFeedback, (void)) \
    X(GLsync, FenceSync, (GLenum, GLbitfield)) \
    X(void, Flush, (void)) \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(void, FramebufferTextureLayer, (GLenum, GLenum, GLuint, GLint, GLint)) \
    X(void, FrontFace, (GLenum)) \
    X(void, GenBuffers, (GLsizei, GLuint *)) \
    X(void, GenFramebuffers, (GLsizei, GLuint *)) \
    X(void, GenQueries, (GLsizei, GLuint *)) \
    X(void, GenRenderbuffers, (GLsizei, GLuint *)) \
    X(void, GenSamplers, (GLsizei, GLuint *)) \
    X(void, GenTextures, (GLsizei, GLuint *)) \
    X(void, GenTransformFeedbacks, (GLsizei, GLuint *)) \
    X(void, GenVertexArrays, (GLsizei, GLuint *)) \
    X(void, GetActiveUniformsiv, (GLuint, GLsizei, const GLuint *, GLenum, GLint *)) \
    X(GLint, GetAttribLocation, (GLuint, const GLchar *)) \
    X(GLenum, GetError, (void)) \
    X(void, GetFramebufferAttachmentParameteriv, (GLenum, GLenum, GLenum, GLint *)) \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, GetProgramiv, (GLuint, GLenum, GLint *)) \
    X(void, GetQueryObjectuiv, (GLuint, GLenum, GLuint *)) \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
    X(const GLubyte *, GetString, (GLenum)) \
    X(GLuint, GetUniformBlockIndex, (GLuint, const GLchar *)) \
    X(void, GetUniformIndices, (GLuint, GLsizei, const GLchar *const *, GLuint *)) \
    X(GLint, GetUniformLocation, (GLuint, const GLchar *)) \
    X(void, LineWidth, (GLfloat)) \
    X(void, LinkProgram, (GLuint)) \
    X(void *, MapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield)) \
    X(void, PauseTransformFeedback, (void)) \
    X(void, PixelStorei, (GLenum, GLint)) \
    X(void, PolygonOffset, (GLfloat, GLfloat)) \
    X(void, ReadBuffer, (GLenum)) \
    X(void, RenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, ResumeTransformFeedback, (void)) \
    X(void, SamplerParameterf, (GLuint, GLenum, GLfloat)) \
    X(void, SamplerParameteri, (GLuint, GLenum, GLint)) \
    X(void, Scissor, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, StencilFunc, (GLenum, GLint, GLuint)) \
    X(void, StencilFuncSeparate, (GLenum, GLenum, GLint, GLuint)) \
    X(void, StencilMask, (GLuint)) \
    X(void, StencilMaskSeparate, (GLenum, GLuint)) \
    X(void, StencilOp, (GLenum, GLenum, GLenum)) \
    X(void, StencilOpSeparate, (GLenum, GLenum, GLenum, GLenum)) \
    X(void, TexParameterf, (GLenum, GLenum, GLfloat)) \
    X(void, TexParameteri, (GLenum, GLenum, GLint)) \
    X(void, TexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, TexStorage3D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei)) \
    X(void, TransformFeedbackVaryings, (GLuint, GLsizei, const GLchar *const *, GLenum)) \
    X(void, Uniform1f, (GLint, GLfloat)) \
    X(void, Uniform1i, (GLint, GLint)) \
    X(void, Uniform1iv, (GLint, GLsizei, const GLint *)) \
    X(void, Uniform1uiv, (GLint, GLsizei, const GLuint *)) \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, Uniform4fv, (GLint, GLsizei, const GLfloat *)) \
    X(void, Uniform4uiv, (GLint, GLsizei, const GLuint *)) \
    X(void, UniformBlockBinding, (GLuint, GLuint, GLuint)) \
    X(GLboolean, UnmapBuffer, (GLenum)) \
    X(void, UseProgram, (GLuint)) \
    X(void, VertexAttrib1fv, (GLuint, const GLfloat *)) \
    X(void, VertexAttrib2fv, (GLuint, const GLfloat *)) \
    X(void, VertexAttrib3fv, (GLuint, const GLfloat *)) \
    X(void, VertexAttrib4fv, (GLuint, const GLfloat *)) \
    X(void, VertexAttribDivisor, (GLuint, GLuint)) \
    X(void, VertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *)) \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, WaitSync, (GLsync, GLbitfield, uint64_t)) \
    /* OpenGL ES extensions that ANGLE has on Metal */ \
    X(void, BlendEquationSeparateiOES, (GLuint, GLenum, GLenum)) \
    X(void, BlendFuncSeparateiOES, (GLuint, GLenum, GLenum, GLenum, GLenum)) \
    X(void, ClipControlEXT, (GLenum, GLenum)) \
    X(void, ColorMaskiOES, (GLuint, GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, DisableiOES, (GLenum, GLuint)) \
    X(void, DrawArraysInstancedBaseInstanceANGLE, (GLenum, GLint, GLsizei, GLsizei, GLuint)) \
    X(void, DrawElementsInstancedBaseVertexBaseInstanceANGLE, (GLenum, GLsizei, GLenum, const void *, GLsizei, GLint, GLuint)) \
    X(void, EnableiOES, (GLenum, GLuint)) \
    X(void, GetActiveUniformBlockivRobustANGLE, (GLuint, GLuint, GLenum, GLsizei, GLsizei *, GLint *)) \
    X(void, GetFloatvRobustANGLE, (GLenum, GLsizei, GLsizei *, GLfloat *)) \
    X(void, GetIntegeri_vRobustANGLE, (GLenum, GLuint, GLsizei, GLsizei *, GLint *)) \
    X(void, GetIntegervRobustANGLE, (GLenum, GLsizei, GLsizei *, GLint *)) \
    X(void, GetQueryObjecti64vEXT, (GLuint, GLenum, int64_t *)) \
    X(void, GetQueryObjectui64vEXT, (GLuint, GLenum, uint64_t *)) \
    X(void, PolygonOffsetClampEXT, (GLfloat, GLfloat, GLfloat)) \
    X(void, QueryCounterEXT, (GLuint, GLenum)) \
    X(void, ReadPixelsRobustANGLE, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLsizei, GLsizei *, GLsizei *, GLsizei *, void *)) \
    X(void, TexImage2DRobustANGLE, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, GLsizei, const void *)) \
    X(void, TexImage3DRobustANGLE, (GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, GLsizei, const void *)) \
    X(void, TexSubImage2DRobustANGLE, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLsizei, const void *)) \
    X(void, TexSubImage3DRobustANGLE, (GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, GLsizei, const void *))

#define EGL_FUNCS(X) \
    X(EGLDisplay, GetPlatformDisplayEXT, (EGLint, void *, const EGLint *)) \
    X(unsigned, Initialize, (EGLDisplay, EGLint *, EGLint *)) \
    X(unsigned, ChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *)) \
    X(unsigned, BindAPI, (EGLint)) \
    X(EGLContext, CreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *)) \
    X(EGLSurface, CreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *)) \
    X(EGLSurface, CreatePbufferFromClientBuffer, (EGLDisplay, EGLint, void *, EGLConfig, const EGLint *)) \
    X(unsigned, MakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext)) \
    X(unsigned, BindTexImage, (EGLDisplay, EGLSurface, EGLint)) \
    X(unsigned, ReleaseTexImage, (EGLDisplay, EGLSurface, EGLint)) \
    X(unsigned, DestroySurface, (EGLDisplay, EGLSurface)) \
    X(unsigned, DestroyContext, (EGLDisplay, EGLContext)) \
    X(unsigned, ReleaseThread, (void)) \
    X(EGLint, GetError, (void))

#define X(ret, name, args) static ret (*gl##name) args;
GL_FUNCS(X)
#undef X
#define X(ret, name, args) static ret (*egl##name) args;
EGL_FUNCS(X)
#undef X
static EGLDisplay display; /* one for the process: ANGLE loads once */
static EGLConfig config;
static pthread_mutex_t gl_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- the module's imports ---- */
#define IMPORTS(X) \
    X(emscripten_webgl_make_context_current) X(emscripten_webgl_get_current_context) X(emscripten_get_now) \
    X(emscripten_is_webgl_context_lost) X(emscripten_resize_heap) X(_emscripten_runtime_keepalive_clear) \
    X(__assert_fail) X(_abort_js) X(__syscall_fcntl64) X(__syscall_ioctl) X(__syscall_openat) X(__syscall_poll) \
    X(fd_close) X(fd_read) X(fd_write) X(fd_seek) X(clock_time_get) X(environ_sizes_get) X(environ_get) X(proc_exit) \
    X(glActiveTexture) X(glAttachShader) X(glBeginQuery) X(glBeginTransformFeedback) X(glBindAttribLocation) \
    X(glBindBufferBase) X(glBindFramebuffer) X(glBindRenderbuffer) X(glBindSampler) X(glBindTexture) \
    X(glBindTransformFeedback) X(glBindVertexArray) X(glBlendColor) X(glBlendEquation) X(glBlendEquationSeparate) \
    X(glBlendEquationSeparateiARB) X(glBlendFunc) X(glBlendFuncSeparate) X(glBlendFuncSeparateiARB) \
    X(glBlitFramebuffer) X(glCheckFramebufferStatus) X(glClear) X(glClearBufferfv) X(glClearBufferiv) \
    X(glClearBufferuiv) X(glClearColor) X(glClearDepth) X(glClearDepthf) X(glClearStencil) X(glClientWaitSync) \
    X(glClipControlEXT) X(glColorMask) X(glColorMaskIndexedEXT) X(glCompileShader) X(glCompressedTexSubImage2D) \
    X(glCompressedTexSubImage3D) X(glCreateProgram) X(glCreateShader) X(glCullFace) X(glDeleteFramebuffers) \
    X(glDeleteProgram) X(glDeleteQueries) X(glDeleteRenderbuffers) X(glDeleteSamplers) X(glDeleteShader) \
    X(glDeleteSync) X(glDeleteTextures) X(glDeleteTransformFeedbacks) X(glDeleteVertexArrays) X(glDepthFunc) \
    X(glDepthMask) X(glDepthRange) X(glDepthRangef) X(glDisable) X(glDisableIndexedEXT) \
    X(glDisableVertexAttribArray) X(glDrawArrays) X(glDrawArraysInstancedARB) X(glDrawArraysInstancedBaseInstance) \
    X(glDrawBuffers) X(glDrawElementsBaseVertex) X(glDrawElementsInstancedBaseInstance) \
    X(glDrawElementsInstancedBaseVertex) X(glDrawElementsInstancedBaseVertexBaseInstance) \
    X(glDrawRangeElementsBaseVertex) X(glEnable) X(glEnableIndexedEXT) X(glEnableVertexAttribArray) X(glEndQuery) \
    X(glFenceSync) X(glFlush) X(glFramebufferRenderbuffer) X(glFramebufferTexture2D) X(glFramebufferTexture3D) \
    X(glFramebufferTexture3DOES) X(glFramebufferTextureLayer) X(glFrontFace) X(glGenBuffers) X(glGenFramebuffers) \
    X(glGenQueries) X(glGenRenderbuffers) X(glGenSamplers) X(glGenTextures) X(glGenTransformFeedbacks) \
    X(glGenVertexArrays) X(glGetActiveUniformBlockiv) X(glGetActiveUniformsiv) X(glGetAttribLocation) X(glGetError) \
    X(glGetFloatv) X(glGetIntegeri_v) X(glGetIntegerv) X(glGetProgramInfoLog) X(glGetProgramiv) \
    X(glGetQueryObjecti64vEXT) X(glGetQueryObjectiv) X(glGetQueryObjectui64vEXT) X(glGetQueryObjectuiv) \
    X(glGetShaderInfoLog) X(glGetShaderiv) X(glGetUniformBlockIndex) X(glGetUniformIndices) X(glGetUniformLocation) \
    X(glLineWidth) X(glLinkProgram) X(glMapBufferRange) X(glPixelStorei) X(glPolygonOffset) X(glPolygonOffsetClampEXT) \
    X(glProgramParameteri) X(glQueryCounterEXT) X(glReadBuffer) X(glReadPixels) X(glRenderbufferStorageMultisample) \
    X(glResumeTransformFeedback) X(glSamplerParameterf) X(glSamplerParameteri) X(glScissor) X(glShaderSource) \
    X(glStencilFunc) X(glStencilFuncSeparate) X(glStencilMask) X(glStencilMaskSeparate) X(glStencilOp) \
    X(glStencilOpSeparate) X(glTexImage2D) X(glTexImage3D) X(glTexParameterf) X(glTexParameteri) X(glTexParameteriv) \
    X(glTexStorage2D) X(glTexStorage3D) X(glTexSubImage2D) X(glTexSubImage3D) X(glTransformFeedbackVaryings) \
    X(glUniform1f) X(glUniform1i) X(glUniform1iv) X(glUniform1uiv) X(glUniform4f) X(glUniform4fv) X(glUniform4uiv) \
    X(glUniformBlockBinding) X(glUnmapBuffer) X(glUseProgram) X(glVertexAttrib1fv) X(glVertexAttrib2fv) \
    X(glVertexAttrib3fv) X(glVertexAttrib4fv) X(glVertexAttribDivisorARB) X(glVertexAttribIPointer) \
    X(glVertexAttribPointer) X(glViewport) X(glWaitSync) X(kw_glBindBuffer) X(kw_glBindBufferRange) X(kw_glBufferData) \
    X(kw_glBufferSubData) X(kw_glCopyBufferSubData) X(kw_glDeleteBuffers) X(kw_glDrawElements) \
    X(kw_glDrawElementsInstanced) X(kw_glDrawRangeElements) X(kw_glEndTransformFeedback) X(kw_glGetString) \
    X(kw_glPauseTransformFeedback)

#define X(name) I_##name,
enum { IMPORTS(X) NIMPORTS };
#undef X
#define X(name) #name,
static const char *const import_names[] = {IMPORTS(X)};
#undef X

#define EXPORTS(X) \
    X(__wasm_call_ctors) X(malloc) X(free) X(kw_virgl_init) X(kw_vgpu_set_profile) X(kw_vgpu_command) X(kw_vgpu_capset) \
    X(kw_vgpu_format) X(kw_vgpu_fence) X(kw_vgpu_fences_done) X(kw_vgpu_present) X(kw_vgpu_save) X(kw_vgpu_save_ptr) \
    X(kw_vgpu_save_len) X(kw_vgpu_save_free) X(kw_vgpu_restore)
#define X(name) E_##name,
enum { EXPORTS(X) NEXPORTS };
#undef X
#define X(name) #name,
static const char *const export_names[] = {EXPORTS(X)};
#undef X

typedef struct { GLenum target; uint32_t ptr, len, access; int64_t offset; } Map;

struct WdVirgl {
    WdConfig cfg;
    WdStats stats;
    CwJit jit;
    CwJitFn fn[NEXPORTS];
    uint16_t import[256];
    uint32_t nimports;
    int dead;
    EGLContext context;
    EGLSurface tiny, shown;
    IOSurfaceRef picture;
    uint32_t pic_w, pic_h;
    GLuint pack_buffer, unpack_buffer, staging, lin_tex, lin_fbo;
    IOSurfaceRef linear;
    EGLSurface lin_egl;
    uint32_t lin_w, lin_h;
    int lin_bad;
    uint32_t pack[4], unpack[4];
    GLsync *syncs;
    uint32_t nsyncs;
    Map maps[4];
    uint32_t scratch, scratch_len;
    uint32_t strings[5];
    GLenum error;
    char line[1024];
    size_t line_len;
};

#if CW_VIRGL_AOT /* desktop/cleverbox_virgl_aot.c has these */
static int module_open(WdVirgl *v, char *why, size_t size);
#endif

static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

static void __attribute__((format(printf, 2, 3))) say(const WdVirgl *v, const char *fmt, ...) {
    if (!v->cfg.log) return;
    char b[1200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    v->cfg.log(b);
}

/* The module's memory, or NULL if [at, at + n) is not all in it. */
static void *mem_at(const WdVirgl *v, uint64_t at, uint64_t n) {
    uint64_t size = v->jit.ctx->reserved[0];
    return at <= size && n <= size - at ? v->jit.mem + at : NULL;
}
static const char *str_at(const WdVirgl *v, uint32_t at) {
    uint64_t size = v->jit.ctx->reserved[0];
    return at && at < size && memchr(v->jit.mem + at, 0, size - at) ? (const char *)v->jit.mem + at : NULL;
}
static uint32_t rd32(const void *p) { uint32_t x; memcpy(&x, p, 4); return x; }

static uint32_t call(WdVirgl *v, int e, uint32_t n, const uint64_t *args) {
    uint64_t out[8] = {0};
    uint32_t nres = 0;
    if (v->dead) return 0;
    uint32_t rc = cw_jit_call_fn(&v->jit, &v->fn[e], args, n, out, &nres);
    if (rc) {
        say(v, "virgl: %s trapped (%u); 3D stops", export_names[e], rc);
        v->dead = 1;
        return 0;
    }
    return (uint32_t)out[0];
}
#define CALL(v, e, ...) call(v, E_##e, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define CALL0(v, e) call(v, E_##e, 0, NULL)

static uint32_t new_string(WdVirgl *v, const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1, p = CALL(v, malloc, n);
    void *to = p ? mem_at(v, p, n) : NULL;
    if (to) memcpy(to, s, n);
    return to ? p : 0;
}

/* What emscripten says of Chromium's WebGL2 on a Mac. virglrenderer's capset, and so the saved
 * machine's, follows from this list. */
static const char *const webgl_extensions[] = {
    "EXT_clip_control", "EXT_color_buffer_float", "EXT_color_buffer_half_float", "EXT_conservative_depth", "EXT_depth_clamp",
    "EXT_disjoint_timer_query_webgl2", "EXT_float_blend", "EXT_polygon_offset_clamp", "EXT_texture_compression_bptc",
    "EXT_texture_compression_rgtc", "EXT_texture_filter_anisotropic", "EXT_texture_norm16", "KHR_parallel_shader_compile",
    "NV_shader_noperspective_interpolation", "OES_texture_float_linear", "WEBGL_blend_func_extended", "WEBGL_clip_cull_distance",
    "WEBGL_compressed_texture_astc", "WEBGL_compressed_texture_etc", "WEBGL_compressed_texture_etc1",
    "WEBGL_compressed_texture_s3tc", "WEBGL_compressed_texture_s3tc_srgb", "WEBGL_debug_renderer_info", "WEBGL_debug_shaders",
    "WEBGL_multi_draw", "WEBGL_polygon_mode"};
#define NEXT (sizeof webgl_extensions / sizeof *webgl_extensions)

static uint32_t gl_string(WdVirgl *v, GLenum name) {
    int k = name == 0x1F00 ? 0 : name == 0x1F01 ? 1 : name == 0x1F02 ? 2 : name == 0x1F03 ? 3 : name == 0x8B8C ? 4 : -1;
    if (k < 0) return 0;
    if (v->strings[k]) return v->strings[k];
    char text[4096];
    switch (k) {
    case 0: case 1: snprintf(text, sizeof text, "%s", (const char *)glGetString(name)); break;
    case 2: snprintf(text, sizeof text, "OpenGL ES 3.0 (WebGL 2.0 (OpenGL ES 3.0 Chromium))"); break;
    case 4: snprintf(text, sizeof text, "OpenGL ES GLSL ES 3.00 (WebGL GLSL ES 3.00 (OpenGL ES GLSL ES 3.0 Chromium))"); break;
    default: {
        size_t n = 0;
        for (size_t i = 0; i < 2 * NEXT; i++)
            n += (size_t)snprintf(text + n, sizeof text - n, "%s%s%s", i ? " " : "", i < NEXT ? "" : "GL_", webgl_extensions[i % NEXT]);
    }
    }
    return v->strings[k] = new_string(v, text);
}

static uint32_t sync_add(WdVirgl *v, GLsync s) {
    if (!s) return 0;
    for (uint32_t i = 0; i < v->nsyncs; i++)
        if (!v->syncs[i]) { v->syncs[i] = s; return i + 1; }
    uint32_t n = v->nsyncs ? v->nsyncs * 2 : 64;
    GLsync *p = realloc(v->syncs, n * sizeof *p);
    if (!p) { glDeleteSync(s); return 0; }
    memset(p + v->nsyncs, 0, (n - v->nsyncs) * sizeof *p);
    v->syncs = p;
    p[v->nsyncs] = s;
    uint32_t id = v->nsyncs + 1;
    v->nsyncs = n;
    return id;
}
static GLsync sync_of(const WdVirgl *v, uint32_t id) { return id && id <= v->nsyncs ? v->syncs[id - 1] : NULL; }

/* The module writes lines; each write may hold a part. */
static void print_text(WdVirgl *v, const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != '\n' && v->line_len < sizeof v->line - 1) { v->line[v->line_len++] = p[i]; continue; }
        v->line[v->line_len] = 0;
        if (v->line_len) say(v, "virgl: %s", v->line);
        v->line_len = 0;
    }
}

static Map *map_of(WdVirgl *v, GLenum target) {
    for (int i = 0; i < 4; i++) if (v->maps[i].ptr && v->maps[i].target == target) return &v->maps[i];
    return NULL;
}

static uint32_t map_buffer(WdVirgl *v, GLenum target, int32_t offset, int32_t length, uint32_t access) {
    Map *m = NULL;
    for (int i = 0; i < 4 && !m; i++) if (!v->maps[i].ptr) m = &v->maps[i];
    if (!m || map_of(v, target) || offset < 0 || length < 0 || !(access & 3)) return 0;
    uint32_t p = CALL(v, malloc, length ? (uint32_t)length : 1);
    uint8_t *to = p ? mem_at(v, p, (uint32_t)length) : NULL;
    if (!to) return 0;
    if (length && (access & 1 || !(access & 0xC))) { /* what a map does not invalidate keeps its contents */
        const void *from = glMapBufferRange(target, offset, length, 1);
        if (from) { memcpy(to, from, (size_t)length); glUnmapBuffer(target); }
        else memset(to, 0, (size_t)length);
    }
    *m = (Map){target, p, (uint32_t)length, access, offset};
    return p;
}

static uint32_t unmap_buffer(WdVirgl *v, GLenum target) {
    Map *m = map_of(v, target);
    if (!m) return 0;
    const void *from = mem_at(v, m->ptr, m->len);
    if (from && m->access & 2 && !(m->access & 0x10) && m->len) glBufferSubData(target, m->offset, m->len, from);
    uint32_t p = m->ptr;
    m->ptr = 0;
    CALL(v, free, p);
    return 1;
}

static const void *offset_ptr(uint64_t x) { return (const void *)(uintptr_t)(uint32_t)x; }

/* OpenGL ES has sized alpha and luminance textures, and BGRA, that a browser refuses. The
 * module tries formats in turn and must come to the same choice as there. */
static int not_in_webgl(WdVirgl *v, GLenum internal, GLenum format) {
    static const uint16_t legacy[] = {0x803C, 0x8040, 0x8045, 0x8816, 0x8818, 0x8819, 0x881C, 0x881E, 0x881F, 0x93A1};
    int bad = format == 0x80E1;
    for (size_t i = 0; i < sizeof legacy / sizeof *legacy; i++) bad |= internal == legacy[i];
    if (bad && !v->error) v->error = 0x0501; /* INVALID_VALUE */
    return bad;
}

/* glTexSubImage2D has the driver pack a large picture into the GPU's layout on this thread.
 * From a buffer, the GPU does it. */
static int upload(WdVirgl *v, const uint64_t *a, const void *px, GLsizei room) {
    const uint32_t w = (uint32_t)a[4], h = (uint32_t)a[5], format = (uint32_t)a[6], type = (uint32_t)a[7];
    if (!room || v->unpack[1] || v->unpack[2] || v->unpack[3] > 4 || format != 0x1908 || type != 0x1401 || w > 16384 || h > 16384) return 0; /* RGBA bytes */
    uint64_t row = 4ull * (v->unpack[0] ? v->unpack[0] : w), n = row * (h - !!h) + 4ull * w;
    if (n < 65536 || n > (uint64_t)room || row < 4ull * w) return 0;
    if (!v->staging) glGenBuffers(1, &v->staging);
    glBindBuffer(0x88EC, v->staging);
    glBufferData(0x88EC, (GLsizeiptr)n, px, 0x88E0);
    glTexSubImage2DRobustANGLE((GLenum)a[0], (GLint)a[1], (GLint)a[2], (GLint)a[3], (GLsizei)w, (GLsizei)h, format, type, 0, NULL);
    glBindBuffer(0x88EC, 0);
    return 1;
}

static IOSurfaceRef linear_surface(WdVirgl *v, uint32_t w, uint32_t h, EGLSurface *out);

/* glReadPixels of a large texture unpacks the GPU's layout on this thread too. Have the GPU
 * copy it to a linear surface and read that. Only exact copies: 8 bits in four linear channels. */
static int download(WdVirgl *v, const uint64_t *a, uint8_t *to, GLsizei room) {
    const uint32_t w = (uint32_t)a[2], h = (uint32_t)a[3];
    const GLint x = (GLint)(uint32_t)a[0], y = (GLint)(uint32_t)a[1];
    static const uint32_t want[][2] = {{0x8210, 0x2601}, {0x8211, 0x8C17}, {0x8212, 8}, {0x8213, 8}, {0x8214, 8}, {0x8215, 8}};
    if ((v->pack[0] && v->pack[0] != w) || v->pack[1] || v->pack[2] || v->pack[3] > 4 || (uint32_t)a[4] != 0x1908 || (uint32_t)a[5] != 0x1401 || w < 64 || h < 64 || w > 8192 || h > 8192 || w * h < 65536 ||
        4ull * w * h > (uint64_t)room) return 0;
    GLint from = 0, buffer = 0, draw = 0, got = 0;
    glGetIntegervRobustANGLE(0x8CAA, 1, NULL, &from);
    glGetIntegervRobustANGLE(0x0C02, 1, NULL, &buffer);
    if (!from || !buffer) return 0;
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        glGetFramebufferAttachmentParameteriv(0x8CA8, (GLenum)buffer, want[i][0], &got);
        if ((uint32_t)got != want[i][1]) return 0;
    }
    if (v->lin_w < w || v->lin_h < h) {
        uint32_t nw = w > v->lin_w ? w : v->lin_w, nh = h > v->lin_h ? h : v->lin_h;
        EGLSurface surface;
        IOSurfaceRef s = linear_surface(v, nw, nh, &surface);
        if (!s) return 0;
        GLint bound = 0;
        if (v->linear) { eglReleaseTexImage(display, v->lin_egl, 0x3084); eglDestroySurface(display, v->lin_egl); CFRelease(v->linear); }
        else { glGenTextures(1, &v->lin_tex); glGenFramebuffers(1, &v->lin_fbo); }
        v->linear = s;
        v->lin_egl = surface;
        v->lin_w = nw;
        v->lin_h = nh;
        glGetIntegervRobustANGLE(0x8069, 1, NULL, &bound);
        glBindTexture(0x0DE1, v->lin_tex);
        v->lin_bad = !eglBindTexImage(display, surface, 0x3084);
        glBindTexture(0x0DE1, (GLuint)bound);
        glGetIntegervRobustANGLE(0x8CA6, 1, NULL, &draw);
        glBindFramebuffer(0x8CA9, v->lin_fbo);
        glFramebufferTexture2D(0x8CA9, 0x8CE0, 0x0DE1, v->lin_tex, 0);
        v->lin_bad |= glCheckFramebufferStatus(0x8CA9) != 0x8CD5;
        glBindFramebuffer(0x8CA9, (GLuint)draw);
    }
    if (v->lin_bad) return 0;
    GLint scissor = 0;
    glGetIntegervRobustANGLE(0x0C11, 1, NULL, &scissor);
    glGetIntegervRobustANGLE(0x8CA6, 1, NULL, &draw);
    if (scissor) glDisable(0x0C11);
    glBindFramebuffer(0x8CA9, v->lin_fbo);
    glBlitFramebuffer(x, y, x + (GLint)w, y + (GLint)h, 0, 0, (GLint)w, (GLint)h, 0x4000, 0x2600);
    glBindFramebuffer(0x8CA9, (GLuint)draw);
    if (scissor) glEnable(0x0C11);
    GLsync done = glFenceSync(0x9117, 0);
    glClientWaitSync(done, 1, 2000000000ull);
    glDeleteSync(done);
    if (IOSurfaceLock(v->linear, kIOSurfaceLockReadOnly, NULL)) return 0;
    const uint8_t *base = IOSurfaceGetBaseAddress(v->linear);
    const size_t row = IOSurfaceGetBytesPerRow(v->linear);
    for (uint32_t i = 0; i < h; i++) {
        const uint32_t *in = (const uint32_t *)(const void *)(base + i * row);
        uint8_t *out = to + 4ull * w * i;
        for (uint32_t k = 0; k < w; k++) { /* BGRA to RGBA */
            uint32_t p = in[k], q = (p & 0xFF00FF00u) | (p >> 16 & 255) | (p & 255) << 16;
            memcpy(out + 4ull * k, &q, 4);
        }
    }
    IOSurfaceUnlock(v->linear, kIOSurfaceLockReadOnly, NULL);
    return 1;
}

/* Bits of the module's floating-point arguments. */
static float F(uint64_t x) { uint32_t b = (uint32_t)x; float f; memcpy(&f, &b, 4); return f; }
static double D(uint64_t x) { double d; memcpy(&d, &x, 8); return d; }

static uint32_t import_call(void *ud, uint32_t func, const uint64_t *a, uint32_t np, uint64_t *res, uint32_t nr) {
    WdVirgl *v = ud;
    (void)np;
    if (nr) res[0] = 0;
    if (func >= v->nimports) return TRAP_HOST;
#define U(i) ((uint32_t)a[i])
#define S(i) ((int32_t)(uint32_t)a[i])
#define B(i) ((GLboolean)((uint32_t)a[i] != 0))
#define AT(p, i, n) void *p = mem_at(v, U(i), (uint64_t)(n)); if (!p) return TRAP_HOST
#define STR(p, i) const char *p = str_at(v, U(i)); if (!p) return TRAP_HOST
#define RET(x) do { res[0] = (uint32_t)(x); return 0; } while (0)
#define REST(i) ((GLsizei)(v->jit.ctx->reserved[0] - U(i) > INT_MAX ? INT_MAX : v->jit.ctx->reserved[0] - U(i)))
/* Pixels: an offset while a pixel buffer is bound, else memory that ANGLE checks itself. */
#define PIXELS(i) const void *px = v->unpack_buffer ? offset_ptr(a[i]) : U(i) ? mem_at(v, U(i), 0) : NULL; \
    GLsizei px_len = v->unpack_buffer || !U(i) ? 0 : REST(i); \
    if (!v->unpack_buffer && U(i) && !px) return TRAP_HOST
#define GEN(name, count, at) do { AT(p_, at, 4ull * U(count)); gl##name(S(count), p_); return 0; } while (0)
    v->stats.gl_calls++;
    switch (v->import[func]) {
    /* emscripten and WASI */
    case I_emscripten_webgl_make_context_current: case I_emscripten_is_webgl_context_lost: return 0;
    case I_emscripten_webgl_get_current_context: RET(1);
    case I_emscripten_get_now: { double t = now_ms(); memcpy(&res[0], &t, 8); return 0; }
    case I_emscripten_resize_heap: return 0; /* it has its maximum already */
    case I__emscripten_runtime_keepalive_clear: return 0;
    case I___assert_fail: {
        const char *what = str_at(v, U(0)), *file = str_at(v, U(1));
        say(v, "virgl: assertion failed: %s at %s:%u", what ? what : "?", file ? file : "?", U(2));
        return TRAP_HOST;
    }
    case I__abort_js: case I_proc_exit: return TRAP_HOST;
    case I___syscall_fcntl64: case I___syscall_ioctl: RET(-28);
    case I___syscall_openat: RET(-44);
    case I___syscall_poll: return 0;
    case I_fd_close: case I_fd_read: case I_fd_seek: RET(8);
    case I_fd_write: {
        AT(vec, 1, 8ull * U(2));
        AT(out, 3, 4);
        uint32_t total = 0;
        for (uint32_t i = 0; i < U(2); i++) {
            uint32_t n = rd32((uint8_t *)vec + 8 * i + 4);
            const char *p = mem_at(v, rd32((uint8_t *)vec + 8 * i), n);
            if (!p) return TRAP_HOST;
            print_text(v, p, n);
            total += n;
        }
        memcpy(out, &total, 4);
        return 0;
    }
    case I_clock_time_get: {
        AT(out, 2, 8);
        uint64_t t = clock_gettime_nsec_np(U(0) ? CLOCK_UPTIME_RAW : CLOCK_REALTIME);
        memcpy(out, &t, 8);
        return 0;
    }
    case I_environ_sizes_get: { AT(p, 0, 4); AT(q, 1, 4); memset(p, 0, 4); memset(q, 0, 4); return 0; }
    case I_environ_get: return 0;

    /* objects */
    case I_glGenBuffers: GEN(GenBuffers, 0, 1);
    case I_glGenFramebuffers: GEN(GenFramebuffers, 0, 1);
    case I_glGenQueries: GEN(GenQueries, 0, 1);
    case I_glGenRenderbuffers: GEN(GenRenderbuffers, 0, 1);
    case I_glGenSamplers: GEN(GenSamplers, 0, 1);
    case I_glGenTextures: GEN(GenTextures, 0, 1);
    case I_glGenTransformFeedbacks: GEN(GenTransformFeedbacks, 0, 1);
    case I_glGenVertexArrays: GEN(GenVertexArrays, 0, 1);
    case I_glDeleteFramebuffers: GEN(DeleteFramebuffers, 0, 1);
    case I_glDeleteQueries: GEN(DeleteQueries, 0, 1);
    case I_glDeleteRenderbuffers: GEN(DeleteRenderbuffers, 0, 1);
    case I_glDeleteSamplers: GEN(DeleteSamplers, 0, 1);
    case I_glDeleteTextures: GEN(DeleteTextures, 0, 1);
    case I_glDeleteTransformFeedbacks: GEN(DeleteTransformFeedbacks, 0, 1);
    case I_glDeleteVertexArrays: GEN(DeleteVertexArrays, 0, 1);
    case I_kw_glDeleteBuffers: {
        AT(p, 1, 4ull * U(0));
        for (uint32_t i = 0; i < U(0); i++) {
            uint32_t id = rd32((uint8_t *)p + 4 * i);
            if (id && id == v->pack_buffer) v->pack_buffer = 0;
            if (id && id == v->unpack_buffer) v->unpack_buffer = 0;
        }
        glDeleteBuffers(S(0), p);
        return 0;
    }

    /* buffers */
    case I_kw_glBindBuffer:
        if (U(0) == 0x88EB) v->pack_buffer = U(1);
        else if (U(0) == 0x88EC) v->unpack_buffer = U(1);
        glBindBuffer(U(0), U(1));
        return 0;
    case I_glBindBufferBase: glBindBufferBase(U(0), U(1), U(2)); return 0;
    case I_kw_glBindBufferRange: {
        GLsizeiptr n = S(4);
        if (U(0) == 0x8A11) n = (n + 15) & ~(GLsizeiptr)15;
        glBindBufferRange(U(0), U(1), U(2), S(3), n);
        return 0;
    }
    case I_kw_glBufferData: {
        GLsizeiptr n = S(1);
        if (!U(2)) { glBufferData(U(0), (n + 15) & ~(GLsizeiptr)15, NULL, U(3)); return 0; }
        AT(p, 2, U(1));
        glBufferData(U(0), n, p, U(3));
        return 0;
    }
    case I_kw_glBufferSubData: { AT(p, 3, U(2)); glBufferSubData(U(0), S(1), S(2), p); return 0; }
    case I_kw_glCopyBufferSubData: glCopyBufferSubData(U(0), U(1), S(2), S(3), S(4)); return 0;
    case I_glMapBufferRange: RET(map_buffer(v, U(0), S(1), S(2), U(3)));
    case I_glUnmapBuffer: RET(unmap_buffer(v, U(0)));

    /* textures */
    case I_glActiveTexture: glActiveTexture(U(0)); return 0;
    case I_glBindTexture: glBindTexture(U(0), U(1)); return 0;
    case I_glBindSampler: glBindSampler(U(0), U(1)); return 0;
    case I_glSamplerParameterf: glSamplerParameterf(U(0), U(1), F(a[2])); return 0;
    case I_glSamplerParameteri: glSamplerParameteri(U(0), U(1), S(2)); return 0;
    case I_glTexParameterf: glTexParameterf(U(0), U(1), F(a[2])); return 0;
    case I_glTexParameteri: glTexParameteri(U(0), U(1), S(2)); return 0;
    case I_glTexParameteriv: { AT(p, 2, 4); glTexParameteri(U(0), U(1), (GLint)rd32(p)); return 0; }
    case I_glPixelStorei:
        if (U(0) - 0x0D02 < 4) v->pack[U(0) - 0x0D02] = U(1); /* row length, skipped rows and pixels, alignment */
        else if (U(0) - 0x0CF2 < 4) v->unpack[U(0) - 0x0CF2] = U(1);
        glPixelStorei(U(0), S(1));
        return 0;
    case I_glTexStorage2D: glTexStorage2D(U(0), S(1), U(2), S(3), S(4)); return 0;
    case I_glTexStorage3D: glTexStorage3D(U(0), S(1), U(2), S(3), S(4), S(5)); return 0;
    case I_glTexImage2D: if (not_in_webgl(v, U(2), U(6))) return 0; { PIXELS(8); glTexImage2DRobustANGLE(U(0), S(1), S(2), S(3), S(4), S(5), U(6), U(7), px_len, px); return 0; }
    case I_glTexImage3D: if (not_in_webgl(v, U(2), U(7))) return 0; { PIXELS(9); glTexImage3DRobustANGLE(U(0), S(1), S(2), S(3), S(4), S(5), S(6), U(7), U(8), px_len, px); return 0; }
    case I_glTexSubImage2D: { PIXELS(8); if (upload(v, a, px, px_len)) return 0; glTexSubImage2DRobustANGLE(U(0), S(1), S(2), S(3), S(4), S(5), U(6), U(7), px_len, px); return 0; }
    case I_glTexSubImage3D: { PIXELS(10); glTexSubImage3DRobustANGLE(U(0), S(1), S(2), S(3), S(4), S(5), S(6), S(7), U(8), U(9), px_len, px); return 0; }
    case I_glCompressedTexSubImage2D: {
        PIXELS(8);
        if (px_len && U(7) > (uint32_t)px_len) return TRAP_HOST; /* ANGLE reads no more than this size */
        glCompressedTexSubImage2D(U(0), S(1), S(2), S(3), S(4), S(5), U(6), S(7), px);
        return 0;
    }
    case I_glCompressedTexSubImage3D: {
        PIXELS(10);
        if (px_len && U(9) > (uint32_t)px_len) return TRAP_HOST;
        glCompressedTexSubImage3D(U(0), S(1), S(2), S(3), S(4), S(5), S(6), S(7), U(8), S(9), px);
        return 0;
    }
    case I_glReadPixels: {
        void *p = v->pack_buffer ? (void *)(uintptr_t)U(6) : mem_at(v, U(6), 0);
        if (!v->pack_buffer && !p) return TRAP_HOST;
        if (!v->pack_buffer && download(v, a, p, REST(6))) return 0;
        glReadPixelsRobustANGLE(S(0), S(1), S(2), S(3), U(4), U(5), v->pack_buffer ? 0 : REST(6), NULL, NULL, NULL, p);
        return 0;
    }

    /* framebuffers */
    case I_glBindFramebuffer: glBindFramebuffer(U(0), U(1)); return 0;
    case I_glBindRenderbuffer: glBindRenderbuffer(U(0), U(1)); return 0;
    case I_glBlitFramebuffer: glBlitFramebuffer(S(0), S(1), S(2), S(3), S(4), S(5), S(6), S(7), U(8), U(9)); return 0;
    case I_glCheckFramebufferStatus: RET(glCheckFramebufferStatus(U(0)));
    case I_glDrawBuffers: { AT(p, 1, 4ull * U(0)); glDrawBuffers(S(0), p); return 0; }
    case I_glReadBuffer: glReadBuffer(U(0)); return 0;
    case I_glFramebufferRenderbuffer: glFramebufferRenderbuffer(U(0), U(1), U(2), U(3)); return 0;
    case I_glFramebufferTexture2D: glFramebufferTexture2D(U(0), U(1), U(2), U(3), S(4)); return 0;
    case I_glFramebufferTexture3D: case I_glFramebufferTexture3DOES:
        glFramebufferTextureLayer(U(0), U(1), U(3), S(4), S(5));
        return 0;
    case I_glFramebufferTextureLayer: glFramebufferTextureLayer(U(0), U(1), U(2), S(3), S(4)); return 0;
    case I_glRenderbufferStorageMultisample: glRenderbufferStorageMultisample(U(0), S(1), U(2), S(3), S(4)); return 0;
    case I_glClear: glClear(U(0)); return 0;
    case I_glClearBufferfv: { AT(p, 2, U(0) == 0x1800 ? 16 : 4); glClearBufferfv(U(0), S(1), p); return 0; }
    case I_glClearBufferiv: { AT(p, 2, U(0) == 0x1800 ? 16 : 4); glClearBufferiv(U(0), S(1), p); return 0; }
    case I_glClearBufferuiv: { AT(p, 2, 16); glClearBufferuiv(U(0), S(1), p); return 0; }
    case I_glClearColor: glClearColor(F(a[0]), F(a[1]), F(a[2]), F(a[3])); return 0;
    case I_glClearDepth: glClearDepthf((GLfloat)D(a[0])); return 0;
    case I_glClearDepthf: glClearDepthf(F(a[0])); return 0;
    case I_glClearStencil: glClearStencil(S(0)); return 0;

    /* state */
    case I_glEnable: if (U(0) != 0x8D69) glEnable(U(0)); return 0; /* PRIMITIVE_RESTART_FIXED_INDEX */
    case I_glDisable: if (U(0) != 0x8D69) glDisable(U(0)); return 0;
    case I_glEnableIndexedEXT: glEnableiOES(U(0), U(1)); return 0;
    case I_glDisableIndexedEXT: glDisableiOES(U(0), U(1)); return 0;
    case I_glBlendColor: glBlendColor(F(a[0]), F(a[1]), F(a[2]), F(a[3])); return 0;
    case I_glBlendEquation: glBlendEquation(U(0)); return 0;
    case I_glBlendEquationSeparate: glBlendEquationSeparate(U(0), U(1)); return 0;
    case I_glBlendEquationSeparateiARB: glBlendEquationSeparateiOES(U(0), U(1), U(2)); return 0;
    case I_glBlendFunc: glBlendFunc(U(0), U(1)); return 0;
    case I_glBlendFuncSeparate: glBlendFuncSeparate(U(0), U(1), U(2), U(3)); return 0;
    case I_glBlendFuncSeparateiARB: glBlendFuncSeparateiOES(U(0), U(1), U(2), U(3), U(4)); return 0;
    case I_glColorMask: glColorMask(B(0), B(1), B(2), B(3)); return 0;
    case I_glColorMaskIndexedEXT: glColorMaskiOES(U(0), B(1), B(2), B(3), B(4)); return 0;
    case I_glCullFace: glCullFace(U(0)); return 0;
    case I_glFrontFace: glFrontFace(U(0)); return 0;
    case I_glClipControlEXT: glClipControlEXT(U(0), U(1)); return 0;
    case I_glDepthFunc: glDepthFunc(U(0)); return 0;
    case I_glDepthMask: glDepthMask(B(0)); return 0;
    case I_glDepthRange: glDepthRangef((GLfloat)D(a[0]), (GLfloat)D(a[1])); return 0;
    case I_glDepthRangef: glDepthRangef(F(a[0]), F(a[1])); return 0;
    case I_glLineWidth: glLineWidth(F(a[0])); return 0;
    case I_glPolygonOffset: glPolygonOffset(F(a[0]), F(a[1])); return 0;
    case I_glPolygonOffsetClampEXT: glPolygonOffsetClampEXT(F(a[0]), F(a[1]), F(a[2])); return 0;
    case I_glScissor: glScissor(S(0), S(1), S(2), S(3)); return 0;
    case I_glViewport: glViewport(S(0), S(1), S(2), S(3)); return 0;
    case I_glStencilFunc: glStencilFunc(U(0), S(1), U(2)); return 0;
    case I_glStencilFuncSeparate: glStencilFuncSeparate(U(0), U(1), S(2), U(3)); return 0;
    case I_glStencilMask: glStencilMask(U(0)); return 0;
    case I_glStencilMaskSeparate: glStencilMaskSeparate(U(0), U(1)); return 0;
    case I_glStencilOp: glStencilOp(U(0), U(1), U(2)); return 0;
    case I_glStencilOpSeparate: glStencilOpSeparate(U(0), U(1), U(2), U(3)); return 0;

    /* shaders */
    case I_glCreateProgram: RET(glCreateProgram());
    case I_glCreateShader: RET(glCreateShader(U(0)));
    case I_glDeleteProgram: glDeleteProgram(U(0)); return 0;
    case I_glDeleteShader: glDeleteShader(U(0)); return 0;
    case I_glAttachShader: glAttachShader(U(0), U(1)); return 0;
    case I_glCompileShader: glCompileShader(U(0)); return 0;
    case I_glLinkProgram: glLinkProgram(U(0)); return 0;
    case I_glUseProgram: glUseProgram(U(0)); return 0;
    case I_glProgramParameteri: return 0; /* only for program binaries */
    case I_glShaderSource: case I_glTransformFeedbackVaryings: case I_glGetUniformIndices: {
        const int shader = v->import[func] == I_glShaderSource;
        uint32_t n = U(1);
        if (n > 4096) return TRAP_HOST;
        AT(list, 2, 4ull * n);
        const void *lens = shader && U(3) ? mem_at(v, U(3), 4ull * n) : NULL;
        if (shader && U(3) && !lens) return TRAP_HOST;
        const char **s = malloc((n + 1) * sizeof *s);
        GLint *len = malloc((n + 1) * sizeof *len);
        int bad = !s || !len;
        for (uint32_t i = 0; i < n && !bad; i++) {
            uint32_t at = rd32((uint8_t *)list + 4 * i);
            GLint want = lens ? (GLint)rd32((const uint8_t *)lens + 4 * i) : -1;
            s[i] = want < 0 ? str_at(v, at) : mem_at(v, at, (uint32_t)want);
            len[i] = want;
            bad = !s[i];
        }
        if (!bad && shader) glShaderSource(U(0), S(1), s, len);
        else if (!bad && v->import[func] == I_glTransformFeedbackVaryings) glTransformFeedbackVaryings(U(0), S(1), s, U(3));
        else if (!bad) {
            void *out = mem_at(v, U(3), 4ull * n);
            if (out) glGetUniformIndices(U(0), S(1), s, out);
            else bad = 1;
        }
        free(s);
        free(len);
        return bad ? TRAP_HOST : 0;
    }
    case I_glBindAttribLocation: { STR(s, 2); glBindAttribLocation(U(0), U(1), s); return 0; }
    case I_glGetAttribLocation: { STR(s, 1); RET(glGetAttribLocation(U(0), s)); }
    case I_glGetUniformLocation: { STR(s, 1); RET(glGetUniformLocation(U(0), s)); }
    case I_glGetUniformBlockIndex: { STR(s, 1); RET(glGetUniformBlockIndex(U(0), s)); }
    case I_glGetProgramiv: { AT(p, 2, 4); glGetProgramiv(U(0), U(1), p); return 0; }
    case I_glGetShaderiv: { AT(p, 2, 4); glGetShaderiv(U(0), U(1), p); return 0; }
    case I_glGetProgramInfoLog: case I_glGetShaderInfoLog: {
        GLsizei n = 0;
        AT(p, 3, U(1));
        (v->import[func] == I_glGetProgramInfoLog ? glGetProgramInfoLog : glGetShaderInfoLog)(U(0), S(1), &n, p);
        if (U(2)) { AT(out, 2, 4); memcpy(out, &n, 4); }
        return 0;
    }
    case I_glGetActiveUniformBlockiv: { AT(p, 3, 4); glGetActiveUniformBlockivRobustANGLE(U(0), U(1), U(2), REST(3) / 4, NULL, p); return 0; }
    case I_glGetActiveUniformsiv: { AT(in, 2, 4ull * U(1)); AT(p, 4, 4ull * U(1)); glGetActiveUniformsiv(U(0), S(1), in, U(3), p); return 0; }
    case I_glUniformBlockBinding: glUniformBlockBinding(U(0), U(1), U(2)); return 0;
    case I_glUniform1f: glUniform1f(S(0), F(a[1])); return 0;
    case I_glUniform1i: glUniform1i(S(0), S(1)); return 0;
    case I_glUniform4f: glUniform4f(S(0), F(a[1]), F(a[2]), F(a[3]), F(a[4])); return 0;
    case I_glUniform1iv: { AT(p, 2, 4ull * U(1)); glUniform1iv(S(0), S(1), p); return 0; }
    case I_glUniform1uiv: { AT(p, 2, 4ull * U(1)); glUniform1uiv(S(0), S(1), p); return 0; }
    case I_glUniform4fv: { AT(p, 2, 16ull * U(1)); glUniform4fv(S(0), S(1), p); return 0; }
    case I_glUniform4uiv: { AT(p, 2, 16ull * U(1)); glUniform4uiv(S(0), S(1), p); return 0; }

    /* vertices and draws */
    case I_glBindVertexArray: glBindVertexArray(U(0)); return 0;
    case I_glEnableVertexAttribArray: glEnableVertexAttribArray(U(0)); return 0;
    case I_glDisableVertexAttribArray: glDisableVertexAttribArray(U(0)); return 0;
    case I_glVertexAttrib1fv: { AT(p, 1, 4); glVertexAttrib1fv(U(0), p); return 0; }
    case I_glVertexAttrib2fv: { AT(p, 1, 8); glVertexAttrib2fv(U(0), p); return 0; }
    case I_glVertexAttrib3fv: { AT(p, 1, 12); glVertexAttrib3fv(U(0), p); return 0; }
    case I_glVertexAttrib4fv: { AT(p, 1, 16); glVertexAttrib4fv(U(0), p); return 0; }
    case I_glVertexAttribDivisorARB: glVertexAttribDivisor(U(0), U(1)); return 0;
    case I_glVertexAttribPointer: glVertexAttribPointer(U(0), S(1), U(2), B(3), S(4), offset_ptr(a[5])); return 0;
    case I_glVertexAttribIPointer: glVertexAttribIPointer(U(0), S(1), U(2), S(3), offset_ptr(a[4])); return 0;
    case I_glDrawArrays: glDrawArrays(U(0), S(1), S(2)); return 0;
    case I_glDrawArraysInstancedARB: glDrawArraysInstanced(U(0), S(1), S(2), S(3)); return 0;
    case I_glDrawArraysInstancedBaseInstance: glDrawArraysInstancedBaseInstanceANGLE(U(0), S(1), S(2), S(3), U(4)); return 0;
    case I_kw_glDrawElements: glDrawElements(U(0), S(1), U(2), offset_ptr(a[3])); return 0;
    case I_kw_glDrawElementsInstanced: glDrawElementsInstanced(U(0), S(1), U(2), offset_ptr(a[3]), S(4)); return 0;
    case I_kw_glDrawRangeElements: glDrawRangeElements(U(0), U(1), U(2), S(3), U(4), offset_ptr(a[5])); return 0;
#define BASED(mode, n, type, at, instances, vertex, instance) \
        glDrawElementsInstancedBaseVertexBaseInstanceANGLE(mode, n, type, offset_ptr(at), instances, vertex, instance); return 0
    case I_glDrawElementsBaseVertex: BASED(U(0), S(1), U(2), a[3], 1, S(4), 0);
    case I_glDrawRangeElementsBaseVertex: BASED(U(0), S(3), U(4), a[5], 1, S(6), 0);
    case I_glDrawElementsInstancedBaseInstance: BASED(U(0), S(1), U(2), a[3], S(4), 0, U(5));
    case I_glDrawElementsInstancedBaseVertex: BASED(U(0), S(1), U(2), a[3], S(4), S(5), 0);
    case I_glDrawElementsInstancedBaseVertexBaseInstance: BASED(U(0), S(1), U(2), a[3], S(4), S(5), U(6));
#undef BASED
    case I_glBindTransformFeedback: glBindTransformFeedback(U(0), U(1)); return 0;
    case I_glBeginTransformFeedback: glBeginTransformFeedback(U(0)); return 0;
    case I_kw_glEndTransformFeedback: glEndTransformFeedback(); return 0;
    case I_kw_glPauseTransformFeedback: glPauseTransformFeedback(); return 0;
    case I_glResumeTransformFeedback: glResumeTransformFeedback(); return 0;

    /* queries and fences */
    case I_glBeginQuery: glBeginQuery(U(0), U(1)); return 0;
    case I_glEndQuery: glEndQuery(U(0)); return 0;
    case I_glQueryCounterEXT: glQueryCounterEXT(U(0), U(1)); return 0;
    case I_glGetQueryObjectiv: case I_glGetQueryObjectuiv: { AT(p, 2, 4); glGetQueryObjectuiv(U(0), U(1), p); return 0; }
    case I_glGetQueryObjecti64vEXT: { AT(p, 2, 8); glGetQueryObjecti64vEXT(U(0), U(1), p); return 0; }
    case I_glGetQueryObjectui64vEXT: { AT(p, 2, 8); glGetQueryObjectui64vEXT(U(0), U(1), p); return 0; }
    case I_glFenceSync: RET(sync_add(v, glFenceSync(U(0), U(1))));
    case I_glClientWaitSync: { GLsync s = sync_of(v, U(0)); RET(s ? glClientWaitSync(s, U(1) | 1, a[2]) : 0x911D); }
    case I_glWaitSync: { GLsync s = sync_of(v, U(0)); if (s) glWaitSync(s, U(1), a[2]); return 0; }
    case I_glDeleteSync: { GLsync s = sync_of(v, U(0)); if (s) { glDeleteSync(s); v->syncs[U(0) - 1] = NULL; } return 0; }
    case I_glFlush: glFlush(); return 0;

    /* what it is */
    case I_glGetError: {
        GLenum e = glGetError();
        if (!e) { e = v->error; v->error = 0; }
        RET(e);
    }
    case I_kw_glGetString: RET(gl_string(v, U(0)));
    case I_glGetFloatv: { AT(p, 1, 4); glGetFloatvRobustANGLE(U(0), REST(1) / 4, NULL, p); return 0; }
    case I_glGetIntegerv: {
        AT(p, 1, 4);
        GLint value;
        switch (U(0)) { /* as emscripten answers them */
        case 0x821B: value = 3; break;  /* MAJOR_VERSION */
        case 0x821C: value = 0; break;
        case 0x821D: value = 2 * (GLint)NEXT; break; /* NUM_EXTENSIONS */
        case 0x8DFA: value = 1; break;  /* SHADER_COMPILER */
        case 0x87FE: case 0x8DF9: value = 0; break; /* program and shader binary formats */
        default: glGetIntegervRobustANGLE(U(0), REST(1) / 4, NULL, p); return 0;
        }
        memcpy(p, &value, 4);
        return 0;
    }
    case I_glGetIntegeri_v: { AT(p, 2, 4); glGetIntegeri_vRobustANGLE(U(0), U(1), REST(2) / 4, NULL, p); return 0; }
    default: return TRAP_HOST;
    }
}

/* ---- ANGLE ---- */
static void *open_lib(const char *dir, const char *name) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path || access(path, R_OK)) return NULL;
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

/* ANGLE comes with every Chromium, so with every Electron application. Ones without
 * EXT_polygon_offset_clamp (the Android emulator's) are too old: they have fewer uniform
 * blocks than the saved machines use. */
static int try_angle(const char *dir, void **egl, void **gles) {
    if (!(*gles = open_lib(dir, "libGLESv2.dylib"))) return 0;
    if (dlsym(*gles, "glPolygonOffsetClampEXT") && (*egl = open_lib(dir, "libEGL.dylib"))) return 1;
    dlclose(*gles);
    return 0;
}
static int find_angle(const char *dir, void **egl, void **gles, char *where, size_t size) {
    static const char *const libs[] = {"Electron Framework.framework/Versions/A/Libraries",
                                       "Chromium Embedded Framework.framework/Versions/A/Libraries",
                                       "Chromium Embedded Framework.framework/Libraries"};
    Dl_info self;
    if (!dir) dir = getenv("CW_ANGLE_DIR");
    if (dir) { snprintf(where, size, "%s", dir); return try_angle(where, egl, gles) ? 0 : -1; }
    static const char *const own[] = {"/angle", "/../Frameworks/angle"}; /* next to this program, or in its app */
    for (size_t i = 0; i < 2 && dladdr((void *)(uintptr_t)find_angle, &self) && self.dli_fname; i++) {
        snprintf(where, size, "%s", self.dli_fname);
        char *slash = strrchr(where, '/');
        if (!slash) break;
        snprintf(slash, size - (size_t)(slash - where), "%s", own[i]);
        if (try_angle(where, egl, gles)) return 0;
    }
    const char *const first = "/Applications/Visual Studio Code.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Libraries";
    snprintf(where, size, "%s", first);
    if (try_angle(where, egl, gles)) return 0;
    DIR *apps = opendir("/Applications");
    for (struct dirent *e; apps && (e = readdir(apps));)
        for (size_t i = 0; i < sizeof libs / sizeof *libs; i++)
            if (snprintf(where, size, "/Applications/%s/Contents/Frameworks/%s", e->d_name, libs[i]) < (int)size && try_angle(where, egl, gles)) {
                closedir(apps);
                return 0;
            }
    if (apps) closedir(apps);
    return -1;
}

static int angle_open(const WdConfig *cfg, char *why, size_t size) {
    void *egl, *gles;
    char where[PATH_MAX];
    if (display) return 0;
    if (find_angle(cfg->angle_dir, &egl, &gles, where, sizeof where)) {
        snprintf(why, size, "no recent ANGLE was found: set CW_ANGLE_DIR to a directory with its libEGL.dylib and libGLESv2.dylib");
        return -1;
    }
    void *(*proc)(const char *) = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
    const char *missing = proc ? NULL : "eglGetProcAddress";
#define X(ret, name, args) if (!missing && !(egl##name = (ret(*) args)(dlsym(egl, "egl" #name) ? dlsym(egl, "egl" #name) : proc("egl" #name)))) missing = "egl" #name;
    EGL_FUNCS(X)
#undef X
#define X(ret, name, args) if (!missing && !(gl##name = (ret(*) args)(dlsym(gles, "gl" #name) ? dlsym(gles, "gl" #name) : proc("gl" #name)))) missing = "gl" #name;
    GL_FUNCS(X)
#undef X
    if (missing) { snprintf(why, size, "%s has no %s", where, missing); return -1; }
    /* EGL_PLATFORM_ANGLE_ANGLE, _TYPE_ANGLE = _TYPE_METAL_ANGLE */
    const EGLint platform[] = {0x3203, 0x3489, 0x3038};
    EGLDisplay d = eglGetPlatformDisplayEXT(0x3202, NULL, platform);
    if (!d || !eglInitialize(d, NULL, NULL)) { snprintf(why, size, "ANGLE cannot use Metal (EGL error 0x%x)", eglGetError()); return -1; }
    const EGLint want[] = {0x3033, 1, 0x3040, 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 0, 0x3026, 0, 0x3038};
    EGLint n = 0;
    if (!eglChooseConfig(d, want, &config, 1, &n) || !n) { snprintf(why, size, "ANGLE has no RGBA configuration"); return -1; }
    eglBindAPI(0x30A0);
    display = d;
    return 0;
}

static int context_open(WdVirgl *v, char *why, size_t size) {
    pthread_mutex_lock(&gl_lock);
    int bad = angle_open(&v->cfg, why, size);
    pthread_mutex_unlock(&gl_lock);
    if (bad) return -1;
    /* Version 3.0, every extension on, fresh textures read as zeros (as in a browser). */
    const EGLint attrs[] = {0x3098, 3, 0x30FB, 0, 0x345F, 1, 0x3453, 1, 0x3038}, small[] = {0x3057, 1, 0x3056, 1, 0x3038};
    v->context = eglCreateContext(display, config, NULL, attrs);
    v->tiny = v->context ? eglCreatePbufferSurface(display, config, small) : NULL;
    if (!v->tiny || !eglMakeCurrent(display, v->tiny, v->tiny, v->context)) {
        snprintf(why, size, "ANGLE gave no OpenGL ES 3 context (EGL error 0x%x)", eglGetError());
        return -1;
    }
    glEnable(0x8D69);
    snprintf(v->stats.renderer, sizeof v->stats.renderer, "%s", (const char *)glGetString(0x1F01));
    return 0;
}

/* ---- the module ---- */
#if !CW_VIRGL_AOT
static int leb(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t x = 0;
    for (int shift = 0; *p < end && shift < 35; shift += 7) {
        uint8_t b = *(*p)++;
        x |= (uint32_t)(b & 127) << shift;
        if (!(b & 128)) { *out = x; return 1; }
    }
    return 0;
}
static int name_at(const uint8_t **p, const uint8_t *end, const char **s, uint32_t *n) {
    if (!leb(p, end, n) || *n > (size_t)(end - *p)) return 0;
    *s = (const char *)*p;
    *p += *n;
    return 1;
}

/* Find what the module imports and exports. The validator has accepted it. */
static const char *bind_module(WdVirgl *v, const uint8_t *wasm, size_t len, uint32_t exports[NEXPORTS]) {
    const uint8_t *p = wasm + 8, *end = wasm + len;
    static _Thread_local char missing[96];
    for (int i = 0; i < NEXPORTS; i++) exports[i] = UINT32_MAX;
    while (p < end) {
        uint32_t id = *p++, size, count, x;
        if (!leb(&p, end, &size) || size > (size_t)(end - p)) return "it is damaged";
        const uint8_t *next = p + size;
        const char *s;
        uint32_t n;
        if (id == 2 && leb(&p, next, &count)) {
            for (uint32_t i = 0; i < count; i++) {
                if (!name_at(&p, next, &s, &n) || !name_at(&p, next, &s, &n) || p >= next || *p++ != 0 || !leb(&p, next, &x)) return "it imports more than functions";
                int k = 0;
                while (k < NIMPORTS && (strlen(import_names[k]) != n || memcmp(import_names[k], s, n))) k++;
                if (k == NIMPORTS || v->nimports == 256) { snprintf(missing, sizeof missing, "it needs %.*s", (int)(n < 64 ? n : 64), s); return missing; }
                v->import[v->nimports++] = (uint16_t)k;
            }
        } else if (id == 7 && leb(&p, next, &count)) {
            for (uint32_t i = 0; i < count && name_at(&p, next, &s, &n) && p < next; i++) {
                uint32_t kind = *p++;
                if (!leb(&p, next, &x)) return "it is damaged";
                for (int k = 0; kind == 0 && k < NEXPORTS; k++)
                    if (strlen(export_names[k]) == n && !memcmp(export_names[k], s, n)) exports[k] = x;
            }
        }
        p = next;
    }
    for (int i = 0; i < NEXPORTS; i++)
        if (exports[i] == UINT32_MAX) { snprintf(missing, sizeof missing, "it has no %s", export_names[i]); return missing; }
    return NULL;
}

static int module_open(WdVirgl *v, char *why, size_t size) {
    double t = now_ms();
    struct stat st;
    int fd = open(v->cfg.virgl_wasm, O_RDONLY | O_CLOEXEC);
    uint8_t *wasm = fd < 0 || fstat(fd, &st) || st.st_size < 8 ? MAP_FAILED : mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (fd >= 0) close(fd);
    if (wasm == MAP_FAILED) { snprintf(why, size, "cannot read %s: %s", v->cfg.virgl_wasm, strerror(errno)); return -1; }
    const size_t len = (size_t)st.st_size;
    uint32_t exports[NEXPORTS], rc = 0;
    const char *bad = bind_module(v, wasm, len, exports);
    if (bad) snprintf(why, size, "%s: %s", v->cfg.virgl_wasm, bad);
    else if (cw_jit_init(&v->jit, CW_JIT_DEFAULT_VM_WORDS, 4ull << 30)) { snprintf(why, size, "out of address space"); bad = ""; }
    if (bad) { munmap(wasm, len); return -1; }
    cw_jit_set_host_fn(&v->jit, import_call, v);
    if (!(rc = cw_jit_load(&v->jit, wasm, len))) {
        v->stats.load_ms = now_ms() - t;
        t = now_ms();
        rc = cw_jit_compile(&v->jit, wasm, len);
        v->stats.jit_ms = now_ms() - t;
    }
    munmap(wasm, len);
    if (rc) { snprintf(why, size, "%s was rejected (error %u)", v->cfg.virgl_wasm, rc); return -1; }
    /* All the memory it may grow to, at once: pages cost nothing before they are used. */
    if (cw_jit_set_mem_pages(&v->jit, (uint32_t)v->jit.vm[VM_MEM_MAX])) { snprintf(why, size, "out of memory"); return -1; }
    for (int i = 0; i < NEXPORTS; i++)
        if (cw_jit_prepare(&v->jit, exports[i], &v->fn[i]) || !v->fn[i].entry) { snprintf(why, size, "%s has no native code", export_names[i]); return -1; }
    const uint32_t nfuncs = v->jit.image->meta[CW_META_NFUNCS];
    v->stats.total = nfuncs - v->nimports;
    for (uint32_t f = v->nimports; f < nfuncs; f++) v->stats.native += cw_jit_native(&v->jit, f) != 0;
    return 0;
}
#endif

WdVirgl *wd_create(const WdConfig *cfg, char *why, size_t why_size) {
    WdVirgl *v = calloc(1, sizeof *v);
    if (!v) { snprintf(why, why_size, "out of memory"); return NULL; }
    v->cfg = *cfg;
    if (module_open(v, why, why_size)) goto fail;
    double t = now_ms();
    if (context_open(v, why, why_size)) goto fail;
    CALL0(v, __wasm_call_ctors);
    int rc = (int)CALL(v, kw_virgl_init, 1);
    if (!rc && !v->dead) rc = (int)CALL(v, kw_vgpu_set_profile, 1);
    v->stats.gl_ms = now_ms() - t;
    if (!rc && !v->dead) return v;
    snprintf(why, why_size, "virglrenderer did not start (error %d)", rc);
fail:
    wd_destroy(v);
    return NULL;
}

void wd_destroy(WdVirgl *v) {
    if (!v) return;
    if (v->context) {
        eglMakeCurrent(display, NULL, NULL, NULL);
        if (v->picture) eglDestroySurface(display, v->shown);
        if (v->linear) eglDestroySurface(display, v->lin_egl);
        if (v->tiny) eglDestroySurface(display, v->tiny);
        eglDestroyContext(display, v->context);
    }
    if (v->picture) CFRelease(v->picture);
    if (v->linear) CFRelease(v->linear);
    if (v->jit.block) cw_jit_free(&v->jit);
    free(v->syncs);
    free(v);
}

const WdStats *wd_stats(const WdVirgl *v) { return &v->stats; }
int wd_dead(const WdVirgl *v) { return v->dead; }

/* ---- calls ---- */
static uint32_t scratch(WdVirgl *v, uint32_t n) {
    if (n <= v->scratch_len) return v->scratch;
    if (v->scratch) CALL(v, free, v->scratch);
    v->scratch_len = n < 65536 ? 65536 : n;
    v->scratch = CALL(v, malloc, v->scratch_len);
    if (!v->scratch || !mem_at(v, v->scratch, v->scratch_len)) v->scratch = v->scratch_len = 0;
    return v->scratch;
}

uint8_t *wd_buffer(WdVirgl *v, uint32_t n) {
    uint32_t p = n <= SCRATCH_MAX ? scratch(v, n + !n) : 0;
    return p ? v->jit.mem + p : NULL;
}

uint32_t wd_command(WdVirgl *v, const uint8_t *cmd, uint32_t len, uint32_t data_len) {
    uint32_t data = v->scratch, c = CALL(v, malloc, len);
    void *to = c ? mem_at(v, c, len) : NULL;
    if (!to) return v->dead ? 0x1200 : 0x1201;
    memcpy(to, cmd, len);
    uint32_t rc = CALL(v, kw_vgpu_command, c, len, data, data_len);
    CALL(v, free, c);
    v->stats.commands++;
    return v->dead ? 0x1200 : rc;
}

uint32_t wd_capset(WdVirgl *v, uint32_t id, uint8_t *out, uint32_t cap) {
    uint32_t p = scratch(v, cap + 4);
    if (!p) return 0;
    int n = (int)CALL(v, kw_vgpu_capset, id, p + 4, cap, p);
    if (n <= 0 || (uint32_t)n > cap) return 0;
    memcpy(out, v->jit.mem + p + 4, (size_t)n);
    /* The module saves no picture of the format B10G10R10X2, so a machine with one could be neither
     * saved nor moved to another mode, and programs take it when it is offered (eglgears does). Both
     * capsets start with a version and the formats to sample from and to draw to, a bit for each. */
    enum { B10G10R10X2 = 233 };
    for (uint32_t set = 0; set < 2; set++) {
        uint32_t at = 4 + 64 * set + B10G10R10X2 / 32 * 4, word;
        if ((uint32_t)n < at + 4) continue;
        memcpy(&word, out + at, 4);
        word &= ~(1u << B10G10R10X2 % 32);
        memcpy(out + at, &word, 4);
    }
    return (uint32_t)n;
}

uint32_t wd_format(WdVirgl *v, uint32_t format) { return CALL(v, kw_vgpu_format, format); }
uint32_t wd_fence(WdVirgl *v) { uint32_t f = CALL0(v, kw_vgpu_fence); glFlush(); return f; }
uint32_t wd_fences_done(WdVirgl *v) { return CALL0(v, kw_vgpu_fences_done); }

/* A picture in memory that both Metal and the CPU use. */
static IOSurfaceRef linear_surface(WdVirgl *v, uint32_t w, uint32_t h, EGLSurface *out) {
    const int32_t num[4] = {(int32_t)w, (int32_t)h, 4, 'BGRA'};
    const void *keys[4] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat}, *values[4];
    for (int i = 0; i < 4; i++) values[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &num[i]);
    CFDictionaryRef d = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    for (int i = 0; i < 4; i++) CFRelease(values[i]);
    if (!s) return NULL;
    /* EGL_IOSURFACE_ANGLE: width, height, plane 0, EGL_TEXTURE_2D, BGRA of bytes, EGL_TEXTURE_RGBA */
    const EGLint attrs[] = {0x3057, (EGLint)w, 0x3056, (EGLint)h, 0x345A, 0, 0x3081, 0x305F, 0x345D, 0x80E1, 0x3080, 0x305E, 0x345C, 0x1401, 0x3038};
    if ((*out = eglCreatePbufferFromClientBuffer(display, 0x3454, (void *)s, config, attrs))) return s;
    say(v, "virgl: no surface for a picture of %ux%u (EGL error 0x%x)", w, h, eglGetError());
    CFRelease(s);
    return NULL;
}

/* The drawing buffer is such a picture. */
static int picture_size(WdVirgl *v, uint32_t w, uint32_t h) {
    if (v->picture && v->pic_w == w && v->pic_h == h) return 0;
    if (v->picture) {
        eglMakeCurrent(display, v->tiny, v->tiny, v->context);
        eglDestroySurface(display, v->shown);
        CFRelease(v->picture);
    }
    v->picture = linear_surface(v, v->pic_w = w, v->pic_h = h, &v->shown);
    return v->picture && eglMakeCurrent(display, v->shown, v->shown, v->context) ? 0 : -1;
}

uint32_t wd_present(WdVirgl *v, uint32_t resource, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (v->dead || picture_size(v, w, h) || (int)CALL(v, kw_vgpu_present, resource, x, y, w, h) < 0) return 0;
    v->stats.frames++;
    return wd_fence(v);
}

int wd_picture(WdVirgl *v, uint32_t *out, uint32_t w, uint32_t h) {
    if (!v->picture || w != v->pic_w || h != v->pic_h || IOSurfaceLock(v->picture, kIOSurfaceLockReadOnly, NULL)) return -1;
    const uint8_t *from = IOSurfaceGetBaseAddress(v->picture);
    size_t row = IOSurfaceGetBytesPerRow(v->picture);
    for (uint32_t y = 0; y < h; y++) memcpy(out + (size_t)y * w, from + (h - 1 - y) * row, (size_t)w * 4); /* OpenGL's rows go up */
    IOSurfaceUnlock(v->picture, kIOSurfaceLockReadOnly, NULL);
    return 0;
}

int wd_save(WdVirgl *v, uint8_t **blob, uint64_t *len) {
    double t = now_ms();
    int rc = (int)CALL0(v, kw_vgpu_save);
    if (rc || v->dead) return rc == -16 ? 1 : -1;
    uint32_t p = CALL0(v, kw_vgpu_save_ptr), n = CALL0(v, kw_vgpu_save_len);
    const void *from = mem_at(v, p, n);
    uint8_t *copy = from && n ? mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0) : MAP_FAILED;
    if (copy != MAP_FAILED) memcpy(copy, from, n);
    CALL0(v, kw_vgpu_save_free);
    if (copy == MAP_FAILED) return -1;
    *blob = copy;
    *len = n;
    v->stats.save_ms = now_ms() - t;
    return 0;
}

int wd_restore(WdVirgl *v, const uint8_t *blob, uint64_t len) {
    double t = now_ms();
    uint32_t p = len < 1u << 30 ? CALL(v, malloc, (uint32_t)len) : 0;
    void *to = p ? mem_at(v, p, len) : NULL;
    if (!to) return -1;
    memcpy(to, blob, len);
    int rc = (int)CALL(v, kw_vgpu_restore, p, (uint32_t)len);
    CALL(v, free, p);
    v->stats.restore_ms = now_ms() - t;
    return rc || v->dead ? -1 : 0;
}
