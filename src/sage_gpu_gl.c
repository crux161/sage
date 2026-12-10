/*
 * Headerless C99 OpenGL 3.3 Core / OpenGL ES 3.1 backend (Grade 2 · Paper).
 *
 * Zero <GL/gl.h> or -lGL link dependency: all GL/GLES functions load through
 * host.get_gl_proc_addr (SDL3 on desktop; static Gallium GLES on KUMO).
 * Detects OpenGL ES vs Desktop GL at runtime from GL_VERSION and selects
 * ESSL 310 (#version 310 es) vs GLSL 330 (#version 330 core) shader sources.
 */
#include "sage_gpu_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;
typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;
typedef unsigned char GLubyte;

enum {
    GL_FALSE = 0,
    GL_TRUE = 1,
    GL_ONE = 1,
    GL_LINES = 0x0001,
    GL_TRIANGLES = 0x0004,
    GL_TRIANGLE_STRIP = 0x0005,
    GL_LESS = 0x0201,
    GL_EQUAL = 0x0202,
    GL_LEQUAL = 0x0203,
    GL_GREATER = 0x0204,
    GL_ALWAYS = 0x0207,
    GL_SRC_ALPHA = 0x0302,
    GL_ONE_MINUS_SRC_ALPHA = 0x0303,
    GL_FRONT = 0x0404,
    GL_BACK = 0x0405,
    GL_CULL_FACE = 0x0B44,
    GL_DEPTH_TEST = 0x0B71,
    GL_BLEND = 0x0BE2,
    GL_SCISSOR_TEST = 0x0C11,
    GL_PACK_ALIGNMENT = 0x0D05,
    GL_UNPACK_ALIGNMENT = 0x0CF5,
    GL_TEXTURE_2D = 0x0DE1,
    GL_UNSIGNED_BYTE = 0x1401,
    GL_UNSIGNED_SHORT = 0x1403,
    GL_UNSIGNED_INT = 0x1405,
    GL_FLOAT = 0x1406,
    GL_HALF_FLOAT = 0x140B,
    GL_DEPTH_COMPONENT = 0x1902,
    GL_RGBA = 0x1908,
    GL_VENDOR = 0x1F00,
    GL_RENDERER = 0x1F01,
    GL_VERSION = 0x1F02,
    GL_NEAREST = 0x2600,
    GL_LINEAR = 0x2601,
    GL_LINEAR_MIPMAP_LINEAR = 0x2703,
    GL_TEXTURE_MAG_FILTER = 0x2800,
    GL_TEXTURE_MIN_FILTER = 0x2801,
    GL_TEXTURE_WRAP_S = 0x2802,
    GL_TEXTURE_WRAP_T = 0x2803,
    GL_REPEAT = 0x2901,
    GL_RGBA8 = 0x8058,
    GL_CLAMP_TO_EDGE = 0x812F,
    GL_MIRRORED_REPEAT = 0x8370,
    GL_TEXTURE0 = 0x84C0,
    GL_TEXTURE_MAX_ANISOTROPY_EXT = 0x84FE,
    GL_DEPTH_STENCIL = 0x84F9,
    GL_RGBA16F = 0x881A,
    GL_RGBA32F = 0x8814,
    GL_ARRAY_BUFFER = 0x8892,
    GL_ELEMENT_ARRAY_BUFFER = 0x8893,
    GL_STATIC_DRAW = 0x88E4,
    GL_DYNAMIC_DRAW = 0x88E8,
    GL_DEPTH24_STENCIL8 = 0x88F0,
    GL_UNIFORM_BUFFER = 0x8A11,
    GL_FRAGMENT_SHADER = 0x8B30,
    GL_VERTEX_SHADER = 0x8B31,
    GL_COMPILE_STATUS = 0x8B81,
    GL_LINK_STATUS = 0x8B82,
    GL_DEPTH_COMPONENT32F = 0x8CAC,
    GL_FRAMEBUFFER_COMPLETE = 0x8CD5,
    GL_NONE = 0x0000,
    GL_COLOR_ATTACHMENT0 = 0x8CE0,
    GL_DEPTH_ATTACHMENT = 0x8D00,
    GL_DEPTH_STENCIL_ATTACHMENT = 0x821A,
    GL_FRAMEBUFFER = 0x8D40,
    GL_SHADER_STORAGE_BUFFER = 0x90D2,
    GL_COMPUTE_SHADER = 0x91B9,
    GL_COLOR_BUFFER_BIT = 0x00004000,
    GL_DEPTH_BUFFER_BIT = 0x00000100,
    GL_SHADER_STORAGE_BARRIER_BIT = 0x00002000,
    GL_INVALID_INDEX = 0xFFFFFFFFu
};

typedef const GLubyte* (*PFN_glGetString)(GLenum);
typedef void (*PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glScissor)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glEnable)(GLenum);
typedef void (*PFN_glDisable)(GLenum);
typedef void (*PFN_glCullFace)(GLenum);
typedef void (*PFN_glDepthFunc)(GLenum);
typedef void (*PFN_glDepthMask)(GLboolean);
typedef void (*PFN_glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
typedef void (*PFN_glBlendFunc)(GLenum, GLenum);
typedef void (*PFN_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glClearDepthf)(GLfloat);
typedef void (*PFN_glClear)(GLbitfield);
typedef void (*PFN_glFinish)(void);
typedef void (*PFN_glPixelStorei)(GLenum, GLint);
typedef void (*PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
typedef void (*PFN_glGenBuffers)(GLsizei, GLuint*);
typedef void (*PFN_glDeleteBuffers)(GLsizei, const GLuint*);
typedef void (*PFN_glBindBuffer)(GLenum, GLuint);
typedef void (*PFN_glBindBufferBase)(GLenum, GLuint, GLuint);
typedef void (*PFN_glBufferData)(GLenum, GLsizeiptr, const void*, GLenum);
typedef void (*PFN_glBufferSubData)(GLenum, GLintptr, GLsizeiptr, const void*);
typedef void (*PFN_glGetBufferSubData)(GLenum, GLintptr, GLsizeiptr, void*);
typedef void (*PFN_glGenTextures)(GLsizei, GLuint*);
typedef void (*PFN_glDeleteTextures)(GLsizei, const GLuint*);
typedef void (*PFN_glActiveTexture)(GLenum);
typedef void (*PFN_glBindTexture)(GLenum, GLuint);
typedef void (*PFN_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
typedef void (*PFN_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*PFN_glTexParameterf)(GLenum, GLenum, GLfloat);
typedef void (*PFN_glGenerateMipmap)(GLenum);
typedef void (*PFN_glGenFramebuffers)(GLsizei, GLuint*);
typedef void (*PFN_glDeleteFramebuffers)(GLsizei, const GLuint*);
typedef void (*PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (*PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFN_glCheckFramebufferStatus)(GLenum);
typedef void (*PFN_glGenVertexArrays)(GLsizei, GLuint*);
typedef void (*PFN_glDeleteVertexArrays)(GLsizei, const GLuint*);
typedef void (*PFN_glBindVertexArray)(GLuint);
typedef void (*PFN_glEnableVertexAttribArray)(GLuint);
typedef void (*PFN_glDisableVertexAttribArray)(GLuint);
typedef void (*PFN_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef GLuint (*PFN_glCreateShader)(GLenum);
typedef void (*PFN_glDeleteShader)(GLuint);
typedef void (*PFN_glShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*);
typedef void (*PFN_glCompileShader)(GLuint);
typedef void (*PFN_glGetShaderiv)(GLuint, GLenum, GLint*);
typedef void (*PFN_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef GLuint (*PFN_glCreateProgram)(void);
typedef void (*PFN_glDeleteProgram)(GLuint);
typedef void (*PFN_glAttachShader)(GLuint, GLuint);
typedef void (*PFN_glLinkProgram)(GLuint);
typedef void (*PFN_glGetProgramiv)(GLuint, GLenum, GLint*);
typedef void (*PFN_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef void (*PFN_glUseProgram)(GLuint);
typedef GLuint (*PFN_glGetUniformBlockIndex)(GLuint, const GLchar*);
typedef void (*PFN_glUniformBlockBinding)(GLuint, GLuint, GLuint);
typedef GLint (*PFN_glGetUniformLocation)(GLuint, const GLchar*);
typedef void (*PFN_glUniform1i)(GLint, GLint);
typedef void (*PFN_glDrawBuffer)(GLenum);
typedef void (*PFN_glReadBuffer)(GLenum);
typedef void (*PFN_glDrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
typedef void (*PFN_glDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void*, GLsizei);
typedef void (*PFN_glDrawArrays)(GLenum, GLint, GLsizei);
typedef void (*PFN_glDrawElements)(GLenum, GLsizei, GLenum, const void*);
typedef void (*PFN_glDispatchCompute)(GLuint, GLuint, GLuint);
typedef void (*PFN_glMemoryBarrier)(GLbitfield);

#define GL_MAX_BUFFERS 1536u
#define GL_MAX_TEXTURES 768u
#define GL_MAX_SAMPLERS 32u
#define GL_MAX_SHADERS 64u
#define GL_MAX_PASSES 32u
#define GL_MAX_PIPELINES 64u
#define GL_PUSH_UBO_BINDING 7u

typedef struct GlBufSlot {
    int occupied;
    uint32_t gen;
    GLuint id;
    GLenum target;
    uint64_t size;
    uint8_t* shadow; /* Enables readback on GLES where glGetBufferSubData is absent. */
} GlBufSlot;

typedef struct GlTexSlot {
    int occupied;
    uint32_t gen;
    GLuint id;
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels;
    SageGpuFormat format;
    uint64_t bytes;
    int is_depth;
} GlTexSlot;

typedef struct GlSamplerSlot {
    int occupied;
    uint32_t gen;
    SageGpuSamplerDesc desc;
} GlSamplerSlot;

typedef struct GlShaderSlot {
    int occupied;
    uint32_t gen;
    GLuint id;
    SageGpuShaderStage stage;
} GlShaderSlot;

typedef struct GlPassSlot {
    int occupied;
    uint32_t gen;
    SageGpuRenderPassDesc desc;
} GlPassSlot;

typedef struct GlPipeSlot {
    int occupied;
    uint32_t gen;
    GLuint program;
    int is_compute;
    SageGpuTopology topology;
    SageGpuCullMode cull_mode;
    int depth_test;
    int depth_write;
    SageGpuCompareOp depth_compare;
    int blend_enable;
    int color_write_disable;
    uint32_t push_constant_size;
    uint32_t vertex_stride;
    uint32_t vertex_attr_count;
    SageGpuVertexAttribute vertex_attrs[SAGE_GPU_MAX_VERTEX_ATTRIBUTES];
} GlPipeSlot;

#define GL_MAX_SWAPCHAINS 8u

typedef struct GlSwapchainSlot {
    int occupied;
    uint32_t gen;
    SageGpuHostHooks host;
    int32_t width;
    int32_t height;
    int32_t vsync;
    int used_this_frame;
} GlSwapchainSlot;

typedef struct GlBackend {
    SageGpuHostHooks host;
    SageGpuPresentMode present_mode;
    int32_t width;
    int32_t height;
    int is_gles;
    int has_compute;
    char device_name[128];
    char api_version[64];
    SageGpuBudgetProfile budget_profile;
    uint64_t memory_budget_bytes;
    uint64_t warning_budget_bytes;
    uint64_t memory_used_bytes;
    double last_gpu_time_ms;
    GlSwapchainSlot swapchains[GL_MAX_SWAPCHAINS];

    GLuint vao;
    GLuint fbo;
    GLuint push_ubo;
    uint8_t* readback_tmp;
    size_t readback_tmp_cap;

    int in_frame;
    int in_render_pass;
    int cur_pass_w;
    int cur_pass_h;
    int cur_pass_uses_swapchain;
    GlPipeSlot* bound_pipe;
    GLenum bound_index_type;
    uint64_t bound_index_offset;

    GlBufSlot buffers[GL_MAX_BUFFERS];
    GlTexSlot textures[GL_MAX_TEXTURES];
    GlSamplerSlot samplers[GL_MAX_SAMPLERS];
    GlShaderSlot shaders[GL_MAX_SHADERS];
    GlPassSlot passes[GL_MAX_PASSES];
    GlPipeSlot pipelines[GL_MAX_PIPELINES];

    /* Function pointers. */
    PFN_glGetString fpGetString;
    PFN_glViewport fpViewport;
    PFN_glScissor fpScissor;
    PFN_glEnable fpEnable;
    PFN_glDisable fpDisable;
    PFN_glCullFace fpCullFace;
    PFN_glDepthFunc fpDepthFunc;
    PFN_glDepthMask fpDepthMask;
    PFN_glColorMask fpColorMask;
    PFN_glBlendFunc fpBlendFunc;
    PFN_glClearColor fpClearColor;
    PFN_glClearDepthf fpClearDepthf;
    PFN_glClear fpClear;
    PFN_glFinish fpFinish;
    PFN_glPixelStorei fpPixelStorei;
    PFN_glReadPixels fpReadPixels;
    PFN_glGenBuffers fpGenBuffers;
    PFN_glDeleteBuffers fpDeleteBuffers;
    PFN_glBindBuffer fpBindBuffer;
    PFN_glBindBufferBase fpBindBufferBase;
    PFN_glBufferData fpBufferData;
    PFN_glBufferSubData fpBufferSubData;
    PFN_glGetBufferSubData fpGetBufferSubData;
    PFN_glGenTextures fpGenTextures;
    PFN_glDeleteTextures fpDeleteTextures;
    PFN_glActiveTexture fpActiveTexture;
    PFN_glBindTexture fpBindTexture;
    PFN_glTexImage2D fpTexImage2D;
    PFN_glTexParameteri fpTexParameteri;
    PFN_glTexParameterf fpTexParameterf;
    PFN_glGenerateMipmap fpGenerateMipmap;
    PFN_glGenFramebuffers fpGenFramebuffers;
    PFN_glDeleteFramebuffers fpDeleteFramebuffers;
    PFN_glBindFramebuffer fpBindFramebuffer;
    PFN_glFramebufferTexture2D fpFramebufferTexture2D;
    PFN_glCheckFramebufferStatus fpCheckFramebufferStatus;
    PFN_glGenVertexArrays fpGenVertexArrays;
    PFN_glDeleteVertexArrays fpDeleteVertexArrays;
    PFN_glBindVertexArray fpBindVertexArray;
    PFN_glEnableVertexAttribArray fpEnableVertexAttribArray;
    PFN_glDisableVertexAttribArray fpDisableVertexAttribArray;
    PFN_glVertexAttribPointer fpVertexAttribPointer;
    PFN_glCreateShader fpCreateShader;
    PFN_glDeleteShader fpDeleteShader;
    PFN_glShaderSource fpShaderSource;
    PFN_glCompileShader fpCompileShader;
    PFN_glGetShaderiv fpGetShaderiv;
    PFN_glGetShaderInfoLog fpGetShaderInfoLog;
    PFN_glCreateProgram fpCreateProgram;
    PFN_glDeleteProgram fpDeleteProgram;
    PFN_glAttachShader fpAttachShader;
    PFN_glLinkProgram fpLinkProgram;
    PFN_glGetProgramiv fpGetProgramiv;
    PFN_glGetProgramInfoLog fpGetProgramInfoLog;
    PFN_glUseProgram fpUseProgram;
    PFN_glGetUniformBlockIndex fpGetUniformBlockIndex;
    PFN_glUniformBlockBinding fpUniformBlockBinding;
    PFN_glGetUniformLocation fpGetUniformLocation;
    PFN_glUniform1i fpUniform1i;
    PFN_glDrawBuffer fpDrawBuffer;
    PFN_glReadBuffer fpReadBuffer;
    PFN_glDrawArraysInstanced fpDrawArraysInstanced;
    PFN_glDrawElementsInstanced fpDrawElementsInstanced;
    PFN_glDrawArrays fpDrawArrays;
    PFN_glDrawElements fpDrawElements;
    PFN_glDispatchCompute fpDispatchCompute;
    PFN_glMemoryBarrier fpMemoryBarrier;
} GlBackend;

static uint64_t gl_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
    return 0u;
}

static uint64_t gl_make_handle(uint32_t idx, uint32_t gen) {
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}

static uint32_t gl_handle_idx(uint64_t h) {
    uint32_t raw = (uint32_t)(h & 0xFFFFFFFFu);
    return raw ? raw - 1u : UINT32_MAX;
}

static uint32_t gl_handle_gen(uint64_t h) { return (uint32_t)(h >> 32); }

static GlBufSlot* gl_get_buf(GlBackend* gl, SageGpuBuffer h) {
    uint32_t i = gl_handle_idx(h);
    return (i < GL_MAX_BUFFERS && gl->buffers[i].occupied && gl->buffers[i].gen == gl_handle_gen(h))
               ? &gl->buffers[i] : NULL;
}
static GlTexSlot* gl_get_tex(GlBackend* gl, SageGpuTexture h) {
    uint32_t i = gl_handle_idx(h);
    return (i < GL_MAX_TEXTURES && gl->textures[i].occupied && gl->textures[i].gen == gl_handle_gen(h))
               ? &gl->textures[i] : NULL;
}
static GlSamplerSlot* gl_get_samp(GlBackend* gl, SageGpuSampler h) {
    uint32_t i = gl_handle_idx(h);
    return (i < GL_MAX_SAMPLERS && gl->samplers[i].occupied && gl->samplers[i].gen == gl_handle_gen(h))
               ? &gl->samplers[i] : NULL;
}
static GlShaderSlot* gl_get_shader(GlBackend* gl, SageGpuShader h) {
    uint32_t i = gl_handle_idx(h);
    return (i < GL_MAX_SHADERS && gl->shaders[i].occupied && gl->shaders[i].gen == gl_handle_gen(h))
               ? &gl->shaders[i] : NULL;
}
static GlPassSlot* gl_get_pass(GlBackend* gl, SageGpuRenderPass h) {
    uint32_t i = gl_handle_idx(h);
    return (i < GL_MAX_PASSES && gl->passes[i].occupied && gl->passes[i].gen == gl_handle_gen(h))
               ? &gl->passes[i] : NULL;
}
static GlPipeSlot* gl_get_pipe(GlBackend* gl, SageGpuPipeline h) {
    uint32_t i = gl_handle_idx(h);
    return (i < GL_MAX_PIPELINES && gl->pipelines[i].occupied && gl->pipelines[i].gen == gl_handle_gen(h))
               ? &gl->pipelines[i] : NULL;
}

static void gl_get_info(const void* impl, SageGpuInfo* out_info) {
    const GlBackend* gl = (const GlBackend*)impl;
    memset(out_info, 0, sizeof(*out_info));
    out_info->backend = SAGE_GPU_BACKEND_GL;
    out_info->present_mode = gl->present_mode;
    memcpy(out_info->device_name, gl->device_name, sizeof(out_info->device_name));
    memcpy(out_info->api_version, gl->api_version, sizeof(out_info->api_version));
    out_info->memory_budget_bytes = gl->memory_budget_bytes;
    out_info->memory_used_bytes = gl->memory_used_bytes;
    out_info->swapchain_width = gl->width;
    out_info->swapchain_height = gl->height;
    out_info->is_gles = gl->is_gles;
    out_info->has_compute = gl->has_compute;
    out_info->has_astc = gl->is_gles ? 1 : 0;
    out_info->has_fp16 = 1;
    out_info->last_gpu_time_ms = gl->last_gpu_time_ms;
    out_info->budget_profile = gl->budget_profile;
    out_info->warning_budget_bytes = gl->warning_budget_bytes;
    out_info->warning_budget_exceeded =
        (gl->warning_budget_bytes > 0u && gl->memory_used_bytes > gl->warning_budget_bytes) ? 1 : 0;
}

static SageResult gl_wait_idle(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    if (gl->fpFinish) gl->fpFinish();
    return SAGE_OK;
}

static SageResult gl_swapchain_resize(void* impl, int32_t w, int32_t h, int32_t vsync) {
    GlBackend* gl = (GlBackend*)impl;
    (void)vsync;
    gl->width = w > 1 ? w : 1;
    gl->height = h > 1 ? h : 1;
    return SAGE_OK;
}

static SageResult gl_buffer_create(void* impl, const SageGpuBufferDesc* desc, SageGpuBuffer* out_buf) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t slot = GL_MAX_BUFFERS;
    uint32_t i;
    GLenum target = GL_ARRAY_BUFFER;
    GLuint id = 0u;
    uint8_t* shadow = NULL;

    if (!desc || desc->size_bytes == 0u || !out_buf) return SAGE_ERR_ARGUMENT;
    if (gl->memory_budget_bytes != SAGE_GPU_MEMORY_BUDGET_UNLIMITED &&
        (desc->size_bytes > gl->memory_budget_bytes ||
         gl->memory_used_bytes > gl->memory_budget_bytes - desc->size_bytes)) return SAGE_ERR_LIMIT;

    for (i = 0u; i < GL_MAX_BUFFERS; ++i) {
        if (!gl->buffers[i].occupied) { slot = i; break; }
    }
    if (slot == GL_MAX_BUFFERS) return SAGE_ERR_LIMIT;

    if (desc->usage & SAGE_GPU_BUFFER_INDEX) target = GL_ELEMENT_ARRAY_BUFFER;
    else if (desc->usage & SAGE_GPU_BUFFER_UNIFORM) target = GL_UNIFORM_BUFFER;
    else if (desc->usage & SAGE_GPU_BUFFER_STORAGE) target = GL_SHADER_STORAGE_BUFFER;

    shadow = (uint8_t*)calloc(1u, (size_t)desc->size_bytes);
    if (!shadow) return SAGE_ERR_NOMEM;
    if (desc->initial_data) memcpy(shadow, desc->initial_data, (size_t)desc->size_bytes);

    gl->fpGenBuffers(1, &id);
    gl->fpBindBuffer(target, id);
    gl->fpBufferData(target, (GLsizeiptr)desc->size_bytes, shadow, GL_DYNAMIC_DRAW);
    gl->fpBindBuffer(target, 0u);

    gl->buffers[slot].occupied = 1;
    gl->buffers[slot].gen++;
    if (gl->buffers[slot].gen == 0u) gl->buffers[slot].gen = 1u;
    gl->buffers[slot].id = id;
    gl->buffers[slot].target = target;
    gl->buffers[slot].size = desc->size_bytes;
    gl->buffers[slot].shadow = shadow;
    gl->memory_used_bytes += desc->size_bytes;
    *out_buf = gl_make_handle(slot, gl->buffers[slot].gen);
    return SAGE_OK;
}

static void gl_buffer_destroy(void* impl, SageGpuBuffer handle) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, handle);
    if (!b) return;
    gl->fpDeleteBuffers(1, &b->id);
    free(b->shadow);
    if (gl->memory_used_bytes >= b->size) gl->memory_used_bytes -= b->size;
    else gl->memory_used_bytes = 0u;
    b->occupied = 0;
    b->id = 0u;
    b->shadow = NULL;
}

static SageResult gl_buffer_upload(void* impl, SageGpuBuffer handle, uint64_t offset, const void* data, uint64_t size) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, handle);
    if (!b || !data || offset > b->size || size > b->size - offset) return SAGE_ERR_ARGUMENT;
    memcpy(b->shadow + offset, data, (size_t)size);
    gl->fpBindBuffer(b->target, b->id);
    gl->fpBufferSubData(b->target, (GLintptr)offset, (GLsizeiptr)size, data);
    gl->fpBindBuffer(b->target, 0u);
    return SAGE_OK;
}

static SageResult gl_buffer_readback(void* impl, SageGpuBuffer handle, uint64_t offset, void* out_data, uint64_t size) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, handle);
    if (!b || !out_data || offset > b->size || size > b->size - offset) return SAGE_ERR_ARGUMENT;
    if (gl->fpFinish) gl->fpFinish();
    if (gl->fpGetBufferSubData) {
        gl->fpBindBuffer(b->target, b->id);
        gl->fpGetBufferSubData(b->target, (GLintptr)offset, (GLsizeiptr)size, out_data);
        gl->fpBindBuffer(b->target, 0u);
    } else {
        memcpy(out_data, b->shadow + offset, (size_t)size);
    }
    return SAGE_OK;
}

static SageResult gl_texture_create(void* impl, const SageGpuTextureDesc* desc, SageGpuTexture* out_tex) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t slot = GL_MAX_TEXTURES;
    uint32_t i;
    GLuint id = 0u;
    GLint internal_fmt = GL_RGBA8;
    GLenum fmt = GL_RGBA;
    GLenum type = GL_UNSIGNED_BYTE;
    int is_depth = 0;
    uint64_t bytes;

    if (!desc || desc->width == 0u || desc->height == 0u || !out_tex) return SAGE_ERR_ARGUMENT;
    bytes = sage_gpu_estimate_texture_bytes(desc->format, desc->width, desc->height,
                                            desc->mip_levels ? desc->mip_levels : 1u);
    if (bytes == 0u) return SAGE_ERR_ARGUMENT;
    if (gl->memory_budget_bytes != SAGE_GPU_MEMORY_BUDGET_UNLIMITED &&
        (bytes > gl->memory_budget_bytes ||
         gl->memory_used_bytes > gl->memory_budget_bytes - bytes)) return SAGE_ERR_LIMIT;

    for (i = 0u; i < GL_MAX_TEXTURES; ++i) {
        if (!gl->textures[i].occupied) { slot = i; break; }
    }
    if (slot == GL_MAX_TEXTURES) return SAGE_ERR_LIMIT;

    switch (desc->format) {
        case SAGE_GPU_FORMAT_RGBA8_UNORM:
        case SAGE_GPU_FORMAT_BGRA8_UNORM:
            internal_fmt = GL_RGBA8; fmt = GL_RGBA; type = GL_UNSIGNED_BYTE; break;
        case SAGE_GPU_FORMAT_RGBA16_FLOAT:
            internal_fmt = GL_RGBA16F; fmt = GL_RGBA; type = GL_FLOAT; break;
        case SAGE_GPU_FORMAT_RGBA32_FLOAT:
            internal_fmt = GL_RGBA32F; fmt = GL_RGBA; type = GL_FLOAT; break;
        case SAGE_GPU_FORMAT_D24_UNORM_S8_UINT:
            internal_fmt = GL_DEPTH24_STENCIL8; fmt = GL_DEPTH_STENCIL; type = GL_UNSIGNED_INT; is_depth = 1; break;
        case SAGE_GPU_FORMAT_D32_FLOAT:
            internal_fmt = GL_DEPTH_COMPONENT32F; fmt = GL_DEPTH_COMPONENT; type = GL_FLOAT; is_depth = 1; break;
        default:
            return SAGE_ERR_ARGUMENT;
    }

    gl->fpGenTextures(1, &id);
    gl->fpBindTexture(GL_TEXTURE_2D, id);
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->fpTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, (GLsizei)desc->width, (GLsizei)desc->height,
                     0, fmt, type, NULL);
    gl->fpBindTexture(GL_TEXTURE_2D, 0u);

    gl->textures[slot].occupied = 1;
    gl->textures[slot].gen++;
    if (gl->textures[slot].gen == 0u) gl->textures[slot].gen = 1u;
    gl->textures[slot].id = id;
    gl->textures[slot].width = desc->width;
    gl->textures[slot].height = desc->height;
    gl->textures[slot].mip_levels = desc->mip_levels ? desc->mip_levels : 1u;
    gl->textures[slot].format = desc->format;
    gl->textures[slot].bytes = bytes;
    gl->textures[slot].is_depth = is_depth;
    gl->memory_used_bytes += bytes;
    *out_tex = gl_make_handle(slot, gl->textures[slot].gen);
    return SAGE_OK;
}

static void gl_texture_destroy(void* impl, SageGpuTexture handle) {
    GlBackend* gl = (GlBackend*)impl;
    GlTexSlot* t = gl_get_tex(gl, handle);
    if (!t) return;
    gl->fpDeleteTextures(1, &t->id);
    if (gl->memory_used_bytes >= t->bytes) gl->memory_used_bytes -= t->bytes;
    else gl->memory_used_bytes = 0u;
    t->occupied = 0;
    t->id = 0u;
}

static SageResult gl_texture_upload(void* impl, SageGpuTexture handle, const void* data, size_t size) {
    GlBackend* gl = (GlBackend*)impl;
    GlTexSlot* t = gl_get_tex(gl, handle);
    if (!t || !data || t->is_depth) return SAGE_ERR_ARGUMENT;
    gl->fpBindTexture(GL_TEXTURE_2D, t->id);
    gl->fpPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (t->format == SAGE_GPU_FORMAT_RGBA32_FLOAT) {
        if (size < (size_t)t->width * t->height * 16u) {
            gl->fpBindTexture(GL_TEXTURE_2D, 0u);
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, (GLsizei)t->width, (GLsizei)t->height,
                         0, GL_RGBA, GL_FLOAT, data);
    } else if (t->format == SAGE_GPU_FORMAT_RGBA16_FLOAT) {
        if (size < (size_t)t->width * t->height * 8u) {
            gl->fpBindTexture(GL_TEXTURE_2D, 0u);
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, (GLsizei)t->width, (GLsizei)t->height,
                         0, GL_RGBA, GL_HALF_FLOAT, data);
    } else {
        if (size < (size_t)t->width * t->height * 4u) {
            gl->fpBindTexture(GL_TEXTURE_2D, 0u);
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)t->width, (GLsizei)t->height,
                         0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    }
    if (t->mip_levels > 1u && gl->fpGenerateMipmap) {
        gl->fpGenerateMipmap(GL_TEXTURE_2D);
    }
    gl->fpBindTexture(GL_TEXTURE_2D, 0u);
    return SAGE_OK;
}

static SageResult gl_texture_upload_mip(void* impl,
                                        SageGpuTexture handle,
                                        uint32_t mip_level,
                                        const void* data,
                                        size_t size) {
    GlBackend* gl = (GlBackend*)impl;
    GlTexSlot* t = gl_get_tex(gl, handle);
    uint32_t mw, mh, m;
    if (!t || !data || t->is_depth || mip_level >= t->mip_levels) return SAGE_ERR_ARGUMENT;
    mw = t->width;
    mh = t->height;
    for (m = 0u; m < mip_level; ++m) {
        mw = mw > 1u ? mw / 2u : 1u;
        mh = mh > 1u ? mh / 2u : 1u;
    }
    gl->fpBindTexture(GL_TEXTURE_2D, t->id);
    gl->fpPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (t->format == SAGE_GPU_FORMAT_RGBA32_FLOAT) {
        if (size < (size_t)mw * (size_t)mh * 16u) {
            gl->fpBindTexture(GL_TEXTURE_2D, 0u);
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpTexImage2D(GL_TEXTURE_2D, (GLint)mip_level, GL_RGBA32F, (GLsizei)mw, (GLsizei)mh,
                         0, GL_RGBA, GL_FLOAT, data);
    } else if (t->format == SAGE_GPU_FORMAT_RGBA16_FLOAT) {
        if (size < (size_t)mw * (size_t)mh * 8u) {
            gl->fpBindTexture(GL_TEXTURE_2D, 0u);
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpTexImage2D(GL_TEXTURE_2D, (GLint)mip_level, GL_RGBA16F, (GLsizei)mw, (GLsizei)mh,
                         0, GL_RGBA, GL_HALF_FLOAT, data);
    } else {
        if (size < (size_t)mw * (size_t)mh * 4u) {
            gl->fpBindTexture(GL_TEXTURE_2D, 0u);
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpTexImage2D(GL_TEXTURE_2D, (GLint)mip_level, GL_RGBA8, (GLsizei)mw, (GLsizei)mh,
                         0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    }
    gl->fpBindTexture(GL_TEXTURE_2D, 0u);
    return SAGE_OK;
}

static SageResult gl_texture_readback_rgba8(void* impl, SageGpuTexture handle, uint8_t* out_rgba, int32_t stride_bytes) {
    GlBackend* gl = (GlBackend*)impl;
    GlTexSlot* t = gl_get_tex(gl, handle);
    size_t tight_bytes;
    uint32_t y;

    if (!t || !out_rgba || t->is_depth || stride_bytes < (int32_t)(t->width * 4u))
        return SAGE_ERR_ARGUMENT;

    tight_bytes = (size_t)t->width * (size_t)t->height * 4u;
    if (tight_bytes > gl->readback_tmp_cap) {
        uint8_t* next = (uint8_t*)realloc(gl->readback_tmp, tight_bytes);
        if (!next) return SAGE_ERR_NOMEM;
        gl->readback_tmp = next;
        gl->readback_tmp_cap = tight_bytes;
    }

    gl->fpBindFramebuffer(GL_FRAMEBUFFER, gl->fbo);
    gl->fpFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->id, 0);
    gl->fpFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0u, 0);
    gl->fpPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl->fpReadPixels(0, 0, (GLsizei)t->width, (GLsizei)t->height, GL_RGBA, GL_UNSIGNED_BYTE, gl->readback_tmp);
    gl->fpBindFramebuffer(GL_FRAMEBUFFER, 0u);

    /* OpenGL origin is bottom-left; flip into top-down RGBA8 matching Ink & Vulkan. */
    for (y = 0u; y < t->height; ++y) {
        const uint8_t* src_row = gl->readback_tmp + (size_t)(t->height - 1u - y) * t->width * 4u;
        uint8_t* dst_row = out_rgba + (size_t)y * (size_t)stride_bytes;
        memcpy(dst_row, src_row, (size_t)t->width * 4u);
    }
    return SAGE_OK;
}

static SageResult gl_sampler_create(void* impl, const SageGpuSamplerDesc* desc, SageGpuSampler* out_s) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t i;
    if (!desc || !out_s) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < GL_MAX_SAMPLERS; ++i) {
        if (!gl->samplers[i].occupied) {
            gl->samplers[i].occupied = 1;
            gl->samplers[i].gen++;
            if (gl->samplers[i].gen == 0u) gl->samplers[i].gen = 1u;
            gl->samplers[i].desc = *desc;
            *out_s = gl_make_handle(i, gl->samplers[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void gl_sampler_destroy(void* impl, SageGpuSampler h) {
    GlBackend* gl = (GlBackend*)impl;
    GlSamplerSlot* s = gl_get_samp(gl, h);
    if (s) s->occupied = 0;
}

static SageResult gl_shader_create(void* impl, const SageGpuShaderDesc* desc, SageGpuShader* out_shader) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t slot = GL_MAX_SHADERS;
    uint32_t i;
    const char* src;
    GLenum gl_stage;
    GLuint sh;
    GLint ok = 0;

    if (!desc || !out_shader) return SAGE_ERR_ARGUMENT;
    src = gl->is_gles
              ? (desc->essl310_source ? desc->essl310_source : desc->glsl330_source)
              : (desc->glsl330_source ? desc->glsl330_source : desc->essl310_source);
    if (!src) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < GL_MAX_SHADERS; ++i) {
        if (!gl->shaders[i].occupied) { slot = i; break; }
    }
    if (slot == GL_MAX_SHADERS) return SAGE_ERR_LIMIT;

    switch (desc->stage) {
        case SAGE_GPU_STAGE_VERTEX:   gl_stage = GL_VERTEX_SHADER; break;
        case SAGE_GPU_STAGE_FRAGMENT: gl_stage = GL_FRAGMENT_SHADER; break;
        case SAGE_GPU_STAGE_COMPUTE:
            if (!gl->has_compute) return SAGE_ERR_RENDER;
            gl_stage = GL_COMPUTE_SHADER;
            break;
        default: return SAGE_ERR_ARGUMENT;
    }

    sh = gl->fpCreateShader(gl_stage);
    if (!sh) return SAGE_ERR_RENDER;
    gl->fpShaderSource(sh, 1, &src, NULL);
    gl->fpCompileShader(sh);
    gl->fpGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei len = 0;
        if (gl->fpGetShaderInfoLog) {
            gl->fpGetShaderInfoLog(sh, (GLsizei)sizeof(log) - 1, &len, log);
            log[len > 0 && len < (GLsizei)sizeof(log) ? len : 0] = '\0';
            fprintf(stderr, "sage_gpu_gl shader compile error: %s\n", log);
        }
        gl->fpDeleteShader(sh);
        return SAGE_ERR_RENDER;
    }

    gl->shaders[slot].occupied = 1;
    gl->shaders[slot].gen++;
    if (gl->shaders[slot].gen == 0u) gl->shaders[slot].gen = 1u;
    gl->shaders[slot].id = sh;
    gl->shaders[slot].stage = desc->stage;
    *out_shader = gl_make_handle(slot, gl->shaders[slot].gen);
    return SAGE_OK;
}

static void gl_shader_destroy(void* impl, SageGpuShader h) {
    GlBackend* gl = (GlBackend*)impl;
    GlShaderSlot* s = gl_get_shader(gl, h);
    if (!s) return;
    gl->fpDeleteShader(s->id);
    s->occupied = 0;
    s->id = 0u;
}

static SageResult gl_render_pass_create(void* impl, const SageGpuRenderPassDesc* desc, SageGpuRenderPass* out_pass) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t i;
    if (!desc || !out_pass) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < GL_MAX_PASSES; ++i) {
        if (!gl->passes[i].occupied) {
            gl->passes[i].occupied = 1;
            gl->passes[i].gen++;
            if (gl->passes[i].gen == 0u) gl->passes[i].gen = 1u;
            gl->passes[i].desc = *desc;
            *out_pass = gl_make_handle(i, gl->passes[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void gl_render_pass_destroy(void* impl, SageGpuRenderPass h) {
    GlBackend* gl = (GlBackend*)impl;
    GlPassSlot* p = gl_get_pass(gl, h);
    if (p) p->occupied = 0;
}

static SageResult gl_graphics_pipeline_create(void* impl, const SageGpuGraphicsPipelineDesc* desc, SageGpuPipeline* out_pipe) {
    GlBackend* gl = (GlBackend*)impl;
    GlShaderSlot* vs;
    GlShaderSlot* fs;
    uint32_t slot = GL_MAX_PIPELINES;
    uint32_t i;
    GLuint prog;
    GLint ok = 0;
    GLuint block_idx;

    if (!desc || !out_pipe || desc->vertex_attribute_count > SAGE_GPU_MAX_VERTEX_ATTRIBUTES)
        return SAGE_ERR_ARGUMENT;
    /* GL 3.3 Core / ESSL 3.1 have no shader storage buffers. */
    if (desc->storage_buffer_count > 0u)
        return SAGE_ERR_UNSUPPORTED;
    vs = gl_get_shader(gl, desc->vertex_shader);
    fs = gl_get_shader(gl, desc->fragment_shader);
    if (!vs || !fs) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < GL_MAX_PIPELINES; ++i) {
        if (!gl->pipelines[i].occupied) { slot = i; break; }
    }
    if (slot == GL_MAX_PIPELINES) return SAGE_ERR_LIMIT;

    prog = gl->fpCreateProgram();
    if (!prog) return SAGE_ERR_RENDER;
    gl->fpAttachShader(prog, vs->id);
    gl->fpAttachShader(prog, fs->id);
    gl->fpLinkProgram(prog);
    gl->fpGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei len = 0;
        if (gl->fpGetProgramInfoLog) {
            gl->fpGetProgramInfoLog(prog, (GLsizei)sizeof(log) - 1, &len, log);
            log[len > 0 && len < (GLsizei)sizeof(log) ? len : 0] = '\0';
            fprintf(stderr, "sage_gpu_gl program link error: %s\n", log);
        }
        gl->fpDeleteProgram(prog);
        return SAGE_ERR_RENDER;
    }

    if (gl->fpGetUniformBlockIndex && gl->fpUniformBlockBinding) {
        block_idx = gl->fpGetUniformBlockIndex(prog, "SagePushConstants");
        if (block_idx != GL_INVALID_INDEX) {
            gl->fpUniformBlockBinding(prog, block_idx, GL_PUSH_UBO_BINDING);
        }
        for (i = 0u; i < desc->uniform_buffer_count && i < GL_PUSH_UBO_BINDING; ++i) {
            char bname[16];
            snprintf(bname, sizeof(bname), "SageUbo%u", i);
            block_idx = gl->fpGetUniformBlockIndex(prog, bname);
            if (block_idx != GL_INVALID_INDEX) {
                gl->fpUniformBlockBinding(prog, block_idx, i);
            }
        }
    }
    if (desc->sampled_texture_count > 0u && gl->fpGetUniformLocation && gl->fpUniform1i) {
        gl->fpUseProgram(prog);
        for (i = 0u; i < SAGE_GPU_MAX_BINDINGS; ++i) {
            char uname[16];
            GLint loc;
            snprintf(uname, sizeof(uname), "u_tex%u", i);
            loc = gl->fpGetUniformLocation(prog, uname);
            if (loc >= 0) gl->fpUniform1i(loc, (GLint)i);
        }
        gl->fpUseProgram(0u);
    }

    gl->pipelines[slot].occupied = 1;
    gl->pipelines[slot].gen++;
    if (gl->pipelines[slot].gen == 0u) gl->pipelines[slot].gen = 1u;
    gl->pipelines[slot].program = prog;
    gl->pipelines[slot].is_compute = 0;
    gl->pipelines[slot].topology = desc->topology;
    gl->pipelines[slot].cull_mode = desc->cull_mode;
    gl->pipelines[slot].depth_test = desc->depth_test;
    gl->pipelines[slot].depth_write = desc->depth_write;
    gl->pipelines[slot].depth_compare = desc->depth_compare;
    gl->pipelines[slot].blend_enable = desc->blend_enable;
    gl->pipelines[slot].color_write_disable = desc->color_write_disable;
    gl->pipelines[slot].push_constant_size = desc->push_constant_size;
    gl->pipelines[slot].vertex_stride = desc->vertex_stride_bytes;
    gl->pipelines[slot].vertex_attr_count = desc->vertex_attribute_count;
    memcpy(gl->pipelines[slot].vertex_attrs, desc->vertex_attributes,
           desc->vertex_attribute_count * sizeof(SageGpuVertexAttribute));
    *out_pipe = gl_make_handle(slot, gl->pipelines[slot].gen);
    return SAGE_OK;
}

static SageResult gl_compute_pipeline_create(void* impl, const SageGpuComputePipelineDesc* desc, SageGpuPipeline* out_pipe) {
    GlBackend* gl = (GlBackend*)impl;
    GlShaderSlot* cs;
    uint32_t slot = GL_MAX_PIPELINES;
    uint32_t i;
    GLuint prog;
    GLint ok = 0;

    if (!gl->has_compute || !desc || !out_pipe) return SAGE_ERR_RENDER;
    cs = gl_get_shader(gl, desc->compute_shader);
    if (!cs) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < GL_MAX_PIPELINES; ++i) {
        if (!gl->pipelines[i].occupied) { slot = i; break; }
    }
    if (slot == GL_MAX_PIPELINES) return SAGE_ERR_LIMIT;

    prog = gl->fpCreateProgram();
    if (!prog) return SAGE_ERR_RENDER;
    gl->fpAttachShader(prog, cs->id);
    gl->fpLinkProgram(prog);
    gl->fpGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        gl->fpDeleteProgram(prog);
        return SAGE_ERR_RENDER;
    }

    gl->pipelines[slot].occupied = 1;
    gl->pipelines[slot].gen++;
    if (gl->pipelines[slot].gen == 0u) gl->pipelines[slot].gen = 1u;
    gl->pipelines[slot].program = prog;
    gl->pipelines[slot].is_compute = 1;
    gl->pipelines[slot].push_constant_size = desc->push_constant_size;
    *out_pipe = gl_make_handle(slot, gl->pipelines[slot].gen);
    return SAGE_OK;
}

static void gl_pipeline_destroy(void* impl, SageGpuPipeline h) {
    GlBackend* gl = (GlBackend*)impl;
    GlPipeSlot* p = gl_get_pipe(gl, h);
    if (!p) return;
    gl->fpDeleteProgram(p->program);
    p->occupied = 0;
    p->program = 0u;
}

static SageResult gl_frame_begin(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    if (gl->in_frame) return SAGE_ERR_BUSY;
    if (gl->host.gl_make_current) {
        SageResult res = gl->host.gl_make_current(gl->host.user_data);
        if (res != SAGE_OK) return res;
    }
    if (gl->host.get_drawable_size && gl->present_mode == SAGE_GPU_PRESENT_SWAPCHAIN) {
        gl->host.get_drawable_size(gl->host.user_data, &gl->width, &gl->height);
    }
    gl->in_frame = 1;
    gl->in_render_pass = 0;
    gl->cur_pass_uses_swapchain = 0;
    gl->bound_pipe = NULL;
    {
        uint32_t si;
        for (si = 0u; si < GL_MAX_SWAPCHAINS; ++si) gl->swapchains[si].used_this_frame = 0;
    }
    return SAGE_OK;
}

static SageResult gl_cmd_begin_render_pass(void* impl, const SageGpuRenderPassBegin* info) {
    GlBackend* gl = (GlBackend*)impl;
    GlPassSlot* rp;
    GLbitfield clear_mask = 0u;
    int32_t w;
    int32_t h;

    if (!gl->in_frame || gl->in_render_pass || !info) return SAGE_ERR_ARGUMENT;
    rp = gl_get_pass(gl, info->render_pass);
    if (!rp) return SAGE_ERR_ARGUMENT;

    if (info->use_swapchain) {
        if (info->swapchain != SAGE_GPU_INVALID_HANDLE) {
            uint32_t idx = gl_handle_idx(info->swapchain);
            if (idx >= GL_MAX_SWAPCHAINS || !gl->swapchains[idx].occupied ||
                gl->swapchains[idx].gen != gl_handle_gen(info->swapchain)) {
                return SAGE_ERR_ARGUMENT;
            }
            if (gl->swapchains[idx].host.gl_make_current) {
                if (gl->swapchains[idx].host.gl_make_current(gl->swapchains[idx].host.user_data) != SAGE_OK)
                    return SAGE_ERR_RENDER;
            }
            gl->fpBindFramebuffer(GL_FRAMEBUFFER, 0u);
            w = gl->swapchains[idx].width;
            h = gl->swapchains[idx].height;
            gl->swapchains[idx].used_this_frame = 1;
        } else {
            if (gl->host.gl_make_current) (void)gl->host.gl_make_current(gl->host.user_data);
            gl->fpBindFramebuffer(GL_FRAMEBUFFER, 0u);
            w = gl->width;
            h = gl->height;
            gl->cur_pass_uses_swapchain = 1;
        }
    } else {
        GlTexSlot* ct = NULL;
        GlTexSlot* dt = NULL;
        if (info->color_texture_count == 0u &&
            (!rp->desc.has_depth_attachment || info->depth_texture == SAGE_GPU_INVALID_HANDLE)) {
            return SAGE_ERR_ARGUMENT;
        }
        gl->fpBindFramebuffer(GL_FRAMEBUFFER, gl->fbo);
        if (info->color_texture_count > 0u) {
            ct = gl_get_tex(gl, info->color_textures[0]);
            if (!ct) return SAGE_ERR_ARGUMENT;
            gl->fpFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct->id, 0);
            if (gl->fpDrawBuffer) gl->fpDrawBuffer(GL_COLOR_ATTACHMENT0);
            if (gl->fpReadBuffer) gl->fpReadBuffer(GL_COLOR_ATTACHMENT0);
        } else {
            gl->fpFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0u, 0);
            if (gl->fpDrawBuffer) gl->fpDrawBuffer(GL_NONE);
            if (gl->fpReadBuffer) gl->fpReadBuffer(GL_NONE);
        }
        if (rp->desc.has_depth_attachment && info->depth_texture != SAGE_GPU_INVALID_HANDLE) {
            dt = gl_get_tex(gl, info->depth_texture);
            if (!dt) return SAGE_ERR_ARGUMENT;
            gl->fpFramebufferTexture2D(
                GL_FRAMEBUFFER,
                dt->format == SAGE_GPU_FORMAT_D24_UNORM_S8_UINT
                    ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
                GL_TEXTURE_2D, dt->id, 0);
        } else {
            gl->fpFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0u, 0);
        }
        if (gl->fpCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            gl->fpBindFramebuffer(GL_FRAMEBUFFER, 0u);
            return SAGE_ERR_RENDER;
        }
        w = info->width > 0 ? info->width : (int32_t)(ct ? ct->width : dt->width);
        h = info->height > 0 ? info->height : (int32_t)(ct ? ct->height : dt->height);
    }

    gl->cur_pass_w = w;
    gl->cur_pass_h = h;
    gl->fpDisable(GL_SCISSOR_TEST);
    gl->fpViewport(0, 0, w, h);

    if (rp->desc.color_attachment_count > 0u &&
        rp->desc.color_attachments[0].load_op == SAGE_GPU_LOAD_OP_CLEAR) {
        if (gl->fpColorMask) gl->fpColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl->fpClearColor(info->color_clears[0].color[0],
                         info->color_clears[0].color[1],
                         info->color_clears[0].color[2],
                         info->color_clears[0].color[3]);
        clear_mask |= GL_COLOR_BUFFER_BIT;
    }
    if (rp->desc.has_depth_attachment &&
        rp->desc.depth_attachment.load_op == SAGE_GPU_LOAD_OP_CLEAR) {
        gl->fpDepthMask(GL_TRUE);
        if (gl->fpClearDepthf) gl->fpClearDepthf(info->depth_clear.depth);
        clear_mask |= GL_DEPTH_BUFFER_BIT;
    }
    if (clear_mask) gl->fpClear(clear_mask);

    gl->in_render_pass = 1;
    return SAGE_OK;
}

static SageResult gl_cmd_next_subpass(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    return gl->in_render_pass ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

static SageResult gl_cmd_end_render_pass(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    if (!gl->in_render_pass) return SAGE_ERR_ARGUMENT;
    gl->fpBindFramebuffer(GL_FRAMEBUFFER, 0u);
    gl->fpDisable(GL_SCISSOR_TEST);
    gl->in_render_pass = 0;
    return SAGE_OK;
}

static SageResult gl_cmd_set_viewport(void* impl, float x, float y, float w, float h) {
    GlBackend* gl = (GlBackend*)impl;
    /* Convert top-left Vulkan viewport coordinates to OpenGL bottom-left. */
    GLint gl_y = gl->cur_pass_h - (GLint)(y + h);
    gl->fpViewport((GLint)x, gl_y, (GLsizei)w, (GLsizei)h);
    return SAGE_OK;
}

static SageResult gl_cmd_set_scissor(void* impl, int32_t x, int32_t y, int32_t w, int32_t h) {
    GlBackend* gl = (GlBackend*)impl;
    GLint gl_y = gl->cur_pass_h - (y + h);
    gl->fpEnable(GL_SCISSOR_TEST);
    gl->fpScissor(x, gl_y, w, h);
    return SAGE_OK;
}

static SageResult gl_cmd_bind_pipeline(void* impl, SageGpuPipeline h) {
    GlBackend* gl = (GlBackend*)impl;
    GlPipeSlot* p = gl_get_pipe(gl, h);
    if (!gl->in_frame || !p) return SAGE_ERR_ARGUMENT;
    gl->fpUseProgram(p->program);
    gl->bound_pipe = p;

    if (!p->is_compute) {
        if (p->cull_mode == SAGE_GPU_CULL_NONE) {
            gl->fpDisable(GL_CULL_FACE);
        } else {
            gl->fpEnable(GL_CULL_FACE);
            gl->fpCullFace(p->cull_mode == SAGE_GPU_CULL_FRONT ? GL_FRONT : GL_BACK);
        }
        if (p->depth_test) {
            GLenum df = GL_ALWAYS;
            gl->fpEnable(GL_DEPTH_TEST);
            if (p->depth_compare == SAGE_GPU_COMPARE_LESS) df = GL_LESS;
            else if (p->depth_compare == SAGE_GPU_COMPARE_LESS_OR_EQUAL) df = GL_LEQUAL;
            else if (p->depth_compare == SAGE_GPU_COMPARE_GREATER) df = GL_GREATER;
            else if (p->depth_compare == SAGE_GPU_COMPARE_EQUAL) df = GL_EQUAL;
            gl->fpDepthFunc(df);
        } else {
            gl->fpDisable(GL_DEPTH_TEST);
        }
        gl->fpDepthMask(p->depth_write ? GL_TRUE : GL_FALSE);
        if (gl->fpColorMask) {
            GLboolean cm = p->color_write_disable ? GL_FALSE : GL_TRUE;
            gl->fpColorMask(cm, cm, cm, cm);
        }
        if (p->blend_enable == 2) {
            gl->fpEnable(GL_BLEND);
            gl->fpBlendFunc(GL_ONE, GL_ONE);
        } else if (p->blend_enable) {
            gl->fpEnable(GL_BLEND);
            gl->fpBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        } else {
            gl->fpDisable(GL_BLEND);
        }
        gl->fpBindVertexArray(gl->vao);
    }
    return SAGE_OK;
}

static SageResult gl_cmd_push_constants(void* impl, const void* data, uint32_t size) {
    GlBackend* gl = (GlBackend*)impl;
    if (!gl->in_frame || !gl->bound_pipe || !data || size == 0u ||
        size > SAGE_GPU_MAX_PUSH_CONSTANT_BYTES) return SAGE_ERR_ARGUMENT;
    gl->fpBindBuffer(GL_UNIFORM_BUFFER, gl->push_ubo);
    gl->fpBufferSubData(GL_UNIFORM_BUFFER, 0, (GLsizeiptr)size, data);
    gl->fpBindBufferBase(GL_UNIFORM_BUFFER, GL_PUSH_UBO_BINDING, gl->push_ubo);
    return SAGE_OK;
}

static SageResult gl_cmd_bind_vertex_buffer(void* impl, SageGpuBuffer h, uint64_t offset) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, h);
    uint32_t i;
    if (!gl->in_frame || !b || !gl->bound_pipe) return SAGE_ERR_ARGUMENT;
    gl->fpBindVertexArray(gl->vao);
    gl->fpBindBuffer(GL_ARRAY_BUFFER, b->id);
    for (i = 0u; i < gl->bound_pipe->vertex_attr_count; ++i) {
        const SageGpuVertexAttribute* a = &gl->bound_pipe->vertex_attrs[i];
        gl->fpEnableVertexAttribArray(a->location);
        gl->fpVertexAttribPointer(a->location, (GLint)a->component_count, GL_FLOAT, GL_FALSE,
                                  (GLsizei)gl->bound_pipe->vertex_stride,
                                  (const void*)(uintptr_t)(offset + a->offset_bytes));
    }
    return SAGE_OK;
}

static SageResult gl_cmd_bind_index_buffer(void* impl, SageGpuBuffer h, uint64_t offset, SageGpuIndexType type) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, h);
    if (!gl->in_frame || !b) return SAGE_ERR_ARGUMENT;
    gl->fpBindVertexArray(gl->vao);
    gl->fpBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b->id);
    gl->bound_index_type = (type == SAGE_GPU_INDEX_UINT16) ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
    gl->bound_index_offset = offset;
    return SAGE_OK;
}

static SageResult gl_cmd_bind_storage_buffer(void* impl, uint32_t binding, SageGpuBuffer h) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, h);
    if (!gl->in_frame || !b || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    gl->fpBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, b->id);
    return SAGE_OK;
}

static SageResult gl_cmd_bind_uniform_buffer(void* impl, uint32_t binding, SageGpuBuffer h) {
    GlBackend* gl = (GlBackend*)impl;
    GlBufSlot* b = gl_get_buf(gl, h);
    if (!gl->in_frame || !b || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    gl->fpBindBufferBase(GL_UNIFORM_BUFFER, binding, b->id);
    return SAGE_OK;
}

static SageResult gl_cmd_bind_texture(void* impl, uint32_t binding, SageGpuTexture tex, SageGpuSampler samp) {
    GlBackend* gl = (GlBackend*)impl;
    GlTexSlot* t = gl_get_tex(gl, tex);
    GlSamplerSlot* s = gl_get_samp(gl, samp);
    if (!gl->in_frame || !t || !s || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    gl->fpActiveTexture(GL_TEXTURE0 + binding);
    gl->fpBindTexture(GL_TEXTURE_2D, t->id);
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        s->desc.min_filter == SAGE_GPU_FILTER_LINEAR
                            ? (t->mip_levels > 1u ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR)
                            : GL_NEAREST);
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                        s->desc.mag_filter == SAGE_GPU_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST);
    if (t->mip_levels > 1u && s->desc.min_filter == SAGE_GPU_FILTER_LINEAR && gl->fpTexParameterf) {
        gl->fpTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 8.0f);
    }
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                        s->desc.address_u == SAGE_GPU_ADDRESS_REPEAT
                            ? GL_REPEAT : (s->desc.address_u == SAGE_GPU_ADDRESS_MIRRORED_REPEAT
                                               ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE));
    gl->fpTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                        s->desc.address_v == SAGE_GPU_ADDRESS_REPEAT
                            ? GL_REPEAT : (s->desc.address_v == SAGE_GPU_ADDRESS_MIRRORED_REPEAT
                                               ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE));
    return SAGE_OK;
}

static GLenum map_gl_topology(SageGpuTopology top) {
    if (top == SAGE_GPU_TOPOLOGY_TRIANGLE_STRIP) return GL_TRIANGLE_STRIP;
    if (top == SAGE_GPU_TOPOLOGY_LINE_LIST) return GL_LINES;
    return GL_TRIANGLES;
}

static SageResult gl_cmd_draw(void* impl, uint32_t vcount, uint32_t icount, uint32_t first_v, uint32_t first_i) {
    GlBackend* gl = (GlBackend*)impl;
    (void)first_i;
    if (!gl->in_render_pass || !gl->bound_pipe || gl->bound_pipe->is_compute) return SAGE_ERR_ARGUMENT;
    gl->fpBindVertexArray(gl->vao);
    if (icount > 1u && gl->fpDrawArraysInstanced) {
        gl->fpDrawArraysInstanced(map_gl_topology(gl->bound_pipe->topology), (GLint)first_v, (GLsizei)vcount, (GLsizei)icount);
    } else {
        gl->fpDrawArrays(map_gl_topology(gl->bound_pipe->topology), (GLint)first_v, (GLsizei)vcount);
    }
    return SAGE_OK;
}

static SageResult gl_cmd_draw_indexed(void* impl, uint32_t idx_count, uint32_t inst_count, uint32_t first_idx, int32_t v_off, uint32_t first_inst) {
    GlBackend* gl = (GlBackend*)impl;
    size_t elem_size = (gl->bound_index_type == GL_UNSIGNED_SHORT) ? 2u : 4u;
    const void* ptr = (const void*)(uintptr_t)(gl->bound_index_offset + (uint64_t)first_idx * elem_size);
    (void)v_off; (void)first_inst;
    if (!gl->in_render_pass || !gl->bound_pipe || gl->bound_pipe->is_compute) return SAGE_ERR_ARGUMENT;
    gl->fpBindVertexArray(gl->vao);
    if (inst_count > 1u && gl->fpDrawElementsInstanced) {
        gl->fpDrawElementsInstanced(map_gl_topology(gl->bound_pipe->topology), (GLsizei)idx_count,
                                    gl->bound_index_type, ptr, (GLsizei)inst_count);
    } else {
        gl->fpDrawElements(map_gl_topology(gl->bound_pipe->topology), (GLsizei)idx_count,
                           gl->bound_index_type, ptr);
    }
    return SAGE_OK;
}

static SageResult gl_cmd_dispatch(void* impl, uint32_t gx, uint32_t gy, uint32_t gz) {
    GlBackend* gl = (GlBackend*)impl;
    if (!gl->has_compute || !gl->in_frame || gl->in_render_pass || !gl->bound_pipe ||
        !gl->bound_pipe->is_compute) return SAGE_ERR_ARGUMENT;
    gl->fpDispatchCompute(gx, gy, gz);
    if (gl->fpMemoryBarrier) gl->fpMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    return SAGE_OK;
}

static SageResult gl_cmd_memory_barrier(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    if (!gl->in_frame) return SAGE_ERR_ARGUMENT;
    if (gl->has_compute && gl->fpMemoryBarrier) gl->fpMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    return SAGE_OK;
}

static SageResult gl_frame_end(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    uint64_t t0;
    uint64_t t1;
    if (!gl->in_frame) return SAGE_ERR_ARGUMENT;
    if (gl->in_render_pass) gl_cmd_end_render_pass(gl);
    t0 = gl_now_ns();
    if (gl->cur_pass_uses_swapchain && gl->host.gl_swap_buffers) {
        SageResult res = gl->host.gl_swap_buffers(gl->host.user_data);
        if (res != SAGE_OK) {
            gl->in_frame = 0;
            return res;
        }
    } else if (gl->fpFinish) {
        gl->fpFinish();
    }
    {
        uint32_t si;
        for (si = 0u; si < GL_MAX_SWAPCHAINS; ++si) {
            if (gl->swapchains[si].occupied && gl->swapchains[si].used_this_frame) {
                if (gl->swapchains[si].host.gl_swap_buffers) {
                    (void)gl->swapchains[si].host.gl_swap_buffers(gl->swapchains[si].host.user_data);
                }
                gl->swapchains[si].used_this_frame = 0;
            }
        }
    }
    t1 = gl_now_ns();
    if (t1 >= t0) gl->last_gpu_time_ms = (double)(t1 - t0) / 1000000.0;
    gl->in_frame = 0;
    return SAGE_OK;
}

static void gl_destroy(void* impl) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t i;
    if (!gl) return;
    if (gl->host.gl_make_current) gl->host.gl_make_current(gl->host.user_data);
    for (i = 0u; i < GL_MAX_PIPELINES; ++i)
        if (gl->pipelines[i].occupied) gl_pipeline_destroy(gl, gl_make_handle(i, gl->pipelines[i].gen));
    for (i = 0u; i < GL_MAX_SHADERS; ++i)
        if (gl->shaders[i].occupied) gl_shader_destroy(gl, gl_make_handle(i, gl->shaders[i].gen));
    for (i = 0u; i < GL_MAX_TEXTURES; ++i)
        if (gl->textures[i].occupied) gl_texture_destroy(gl, gl_make_handle(i, gl->textures[i].gen));
    for (i = 0u; i < GL_MAX_BUFFERS; ++i)
        if (gl->buffers[i].occupied) gl_buffer_destroy(gl, gl_make_handle(i, gl->buffers[i].gen));
    if (gl->push_ubo && gl->fpDeleteBuffers) gl->fpDeleteBuffers(1, &gl->push_ubo);
    if (gl->fbo && gl->fpDeleteFramebuffers) gl->fpDeleteFramebuffers(1, &gl->fbo);
    if (gl->vao && gl->fpDeleteVertexArrays) gl->fpDeleteVertexArrays(1, &gl->vao);
    free(gl->readback_tmp);
    free(gl);
}

static SageResult gl_swapchain_create(void* impl, const SageGpuSwapchainDesc* desc, SageGpuSwapchain* out_sc) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t i;
    if (!desc || !out_sc || desc->width <= 0 || desc->height <= 0) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < GL_MAX_SWAPCHAINS; ++i) {
        if (!gl->swapchains[i].occupied) {
            gl->swapchains[i].occupied = 1;
            gl->swapchains[i].gen++;
            if (gl->swapchains[i].gen == 0u) gl->swapchains[i].gen = 1u;
            gl->swapchains[i].host = desc->host;
            gl->swapchains[i].width = desc->width;
            gl->swapchains[i].height = desc->height;
            gl->swapchains[i].vsync = desc->vsync ? 1 : 0;
            gl->swapchains[i].used_this_frame = 0;
            *out_sc = gl_make_handle(i, gl->swapchains[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static SageResult gl_swapchain_resize_handle(void* impl, SageGpuSwapchain sc, int32_t w, int32_t h, int32_t vsync) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t idx = gl_handle_idx(sc);
    if (idx >= GL_MAX_SWAPCHAINS || !gl->swapchains[idx].occupied ||
        gl->swapchains[idx].gen != gl_handle_gen(sc) || w <= 0 || h <= 0) return SAGE_ERR_ARGUMENT;
    gl->swapchains[idx].width = w;
    gl->swapchains[idx].height = h;
    gl->swapchains[idx].vsync = vsync ? 1 : 0;
    return SAGE_OK;
}

static void gl_swapchain_destroy_handle(void* impl, SageGpuSwapchain sc) {
    GlBackend* gl = (GlBackend*)impl;
    uint32_t idx = gl_handle_idx(sc);
    if (idx < GL_MAX_SWAPCHAINS && gl->swapchains[idx].occupied &&
        gl->swapchains[idx].gen == gl_handle_gen(sc)) {
        gl->swapchains[idx].occupied = 0;
    }
}

static SageResult gl_swapchain_get_size(const void* impl, SageGpuSwapchain sc, int32_t* out_w, int32_t* out_h) {
    const GlBackend* gl = (const GlBackend*)impl;
    uint32_t idx = gl_handle_idx(sc);
    if (idx >= GL_MAX_SWAPCHAINS || !gl->swapchains[idx].occupied ||
        gl->swapchains[idx].gen != gl_handle_gen(sc)) return SAGE_ERR_ARGUMENT;
    if (out_w) *out_w = gl->swapchains[idx].width;
    if (out_h) *out_h = gl->swapchains[idx].height;
    return SAGE_OK;
}

static const SageGpuBackendOps kGlOps = {
    gl_destroy,
    gl_get_info,
    gl_wait_idle,
    gl_swapchain_resize,
    gl_buffer_create,
    gl_buffer_destroy,
    gl_buffer_upload,
    gl_buffer_readback,
    gl_texture_create,
    gl_texture_destroy,
    gl_texture_upload,
    gl_texture_upload_mip,
    gl_texture_readback_rgba8,
    gl_sampler_create,
    gl_sampler_destroy,
    gl_shader_create,
    gl_shader_destroy,
    gl_render_pass_create,
    gl_render_pass_destroy,
    gl_graphics_pipeline_create,
    gl_compute_pipeline_create,
    gl_pipeline_destroy,
    gl_frame_begin,
    gl_cmd_begin_render_pass,
    gl_cmd_next_subpass,
    gl_cmd_end_render_pass,
    gl_cmd_set_viewport,
    gl_cmd_set_scissor,
    gl_cmd_bind_pipeline,
    gl_cmd_push_constants,
    gl_cmd_bind_vertex_buffer,
    gl_cmd_bind_index_buffer,
    gl_cmd_bind_storage_buffer,
    gl_cmd_bind_uniform_buffer,
    gl_cmd_bind_texture,
    gl_cmd_draw,
    gl_cmd_draw_indexed,
    gl_cmd_dispatch,
    gl_cmd_memory_barrier,
    gl_frame_end,
    NULL,
    NULL,
    gl_swapchain_create,
    gl_swapchain_resize_handle,
    gl_swapchain_destroy_handle,
    gl_swapchain_get_size,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL
};

#define LOAD_GL(field, sym) \
    do { gl->field = (PFN_##sym)gl->host.get_gl_proc_addr(gl->host.user_data, #sym); if (!gl->field) goto fail; } while (0)
#define LOAD_GL_OPT(field, sym) \
    do { gl->field = (PFN_##sym)gl->host.get_gl_proc_addr(gl->host.user_data, #sym); } while (0)

void* sage_gpu_gl_create(const SageGpuDeviceConfig* config, const SageGpuBackendOps** out_ops) {
    GlBackend* gl;
    const char* ver_str;
    const char* ren_str;
    uint8_t zero_push[SAGE_GPU_MAX_PUSH_CONSTANT_BYTES];

    if (!config || !config->host.get_gl_proc_addr) return NULL;
    if (config->host.gl_make_current &&
        config->host.gl_make_current(config->host.user_data) != SAGE_OK) {
        return NULL;
    }

    gl = (GlBackend*)calloc(1u, sizeof(*gl));
    if (!gl) return NULL;
    gl->host = config->host;
    gl->present_mode = config->present_mode;
    gl->width = config->surface_width > 0 ? config->surface_width : 960;
    gl->height = config->surface_height > 0 ? config->surface_height : 540;
    gl->budget_profile = config->budget_profile;
    gl->warning_budget_bytes = config->warning_budget_bytes;
    gl->memory_budget_bytes = config->memory_budget_bytes
                                  ? config->memory_budget_bytes
                                  : SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;

    LOAD_GL(fpGetString, glGetString);
    LOAD_GL(fpViewport, glViewport);
    LOAD_GL(fpScissor, glScissor);
    LOAD_GL(fpEnable, glEnable);
    LOAD_GL(fpDisable, glDisable);
    LOAD_GL(fpCullFace, glCullFace);
    LOAD_GL(fpDepthFunc, glDepthFunc);
    LOAD_GL(fpDepthMask, glDepthMask);
    LOAD_GL_OPT(fpColorMask, glColorMask);
    LOAD_GL(fpBlendFunc, glBlendFunc);
    LOAD_GL(fpClearColor, glClearColor);
    LOAD_GL_OPT(fpClearDepthf, glClearDepthf);
    LOAD_GL(fpClear, glClear);
    LOAD_GL(fpFinish, glFinish);
    LOAD_GL(fpPixelStorei, glPixelStorei);
    LOAD_GL(fpReadPixels, glReadPixels);
    LOAD_GL(fpGenBuffers, glGenBuffers);
    LOAD_GL(fpDeleteBuffers, glDeleteBuffers);
    LOAD_GL(fpBindBuffer, glBindBuffer);
    LOAD_GL(fpBindBufferBase, glBindBufferBase);
    LOAD_GL(fpBufferData, glBufferData);
    LOAD_GL(fpBufferSubData, glBufferSubData);
    LOAD_GL_OPT(fpGetBufferSubData, glGetBufferSubData);
    LOAD_GL(fpGenTextures, glGenTextures);
    LOAD_GL(fpDeleteTextures, glDeleteTextures);
    LOAD_GL(fpActiveTexture, glActiveTexture);
    LOAD_GL(fpBindTexture, glBindTexture);
    LOAD_GL(fpTexImage2D, glTexImage2D);
    LOAD_GL(fpTexParameteri, glTexParameteri);
    LOAD_GL_OPT(fpTexParameterf, glTexParameterf);
    LOAD_GL_OPT(fpGenerateMipmap, glGenerateMipmap);
    LOAD_GL(fpGenFramebuffers, glGenFramebuffers);
    LOAD_GL(fpDeleteFramebuffers, glDeleteFramebuffers);
    LOAD_GL(fpBindFramebuffer, glBindFramebuffer);
    LOAD_GL(fpFramebufferTexture2D, glFramebufferTexture2D);
    LOAD_GL(fpCheckFramebufferStatus, glCheckFramebufferStatus);
    LOAD_GL(fpGenVertexArrays, glGenVertexArrays);
    LOAD_GL(fpDeleteVertexArrays, glDeleteVertexArrays);
    LOAD_GL(fpBindVertexArray, glBindVertexArray);
    LOAD_GL(fpEnableVertexAttribArray, glEnableVertexAttribArray);
    LOAD_GL(fpDisableVertexAttribArray, glDisableVertexAttribArray);
    LOAD_GL(fpVertexAttribPointer, glVertexAttribPointer);
    LOAD_GL(fpCreateShader, glCreateShader);
    LOAD_GL(fpDeleteShader, glDeleteShader);
    LOAD_GL(fpShaderSource, glShaderSource);
    LOAD_GL(fpCompileShader, glCompileShader);
    LOAD_GL(fpGetShaderiv, glGetShaderiv);
    LOAD_GL_OPT(fpGetShaderInfoLog, glGetShaderInfoLog);
    LOAD_GL(fpCreateProgram, glCreateProgram);
    LOAD_GL(fpDeleteProgram, glDeleteProgram);
    LOAD_GL(fpAttachShader, glAttachShader);
    LOAD_GL(fpLinkProgram, glLinkProgram);
    LOAD_GL(fpGetProgramiv, glGetProgramiv);
    LOAD_GL_OPT(fpGetProgramInfoLog, glGetProgramInfoLog);
    LOAD_GL(fpUseProgram, glUseProgram);
    LOAD_GL_OPT(fpGetUniformBlockIndex, glGetUniformBlockIndex);
    LOAD_GL_OPT(fpUniformBlockBinding, glUniformBlockBinding);
    LOAD_GL_OPT(fpGetUniformLocation, glGetUniformLocation);
    LOAD_GL_OPT(fpUniform1i, glUniform1i);
    LOAD_GL_OPT(fpDrawBuffer, glDrawBuffer);
    LOAD_GL_OPT(fpReadBuffer, glReadBuffer);
    LOAD_GL_OPT(fpDrawArraysInstanced, glDrawArraysInstanced);
    LOAD_GL_OPT(fpDrawElementsInstanced, glDrawElementsInstanced);
    LOAD_GL(fpDrawArrays, glDrawArrays);
    LOAD_GL(fpDrawElements, glDrawElements);
    LOAD_GL_OPT(fpDispatchCompute, glDispatchCompute);
    LOAD_GL_OPT(fpMemoryBarrier, glMemoryBarrier);

    ver_str = (const char*)gl->fpGetString(GL_VERSION);
    ren_str = (const char*)gl->fpGetString(GL_RENDERER);
    if (!ver_str) goto fail;
    snprintf(gl->api_version, sizeof(gl->api_version), "%s", ver_str);
    snprintf(gl->device_name, sizeof(gl->device_name), "%s", ren_str ? ren_str : "OpenGL Device");
    gl->is_gles = (strstr(ver_str, "OpenGL ES") != NULL) ? 1 : 0;
    gl->has_compute = (gl->fpDispatchCompute != NULL) ? 1 : 0;

    gl->fpGenVertexArrays(1, &gl->vao);
    gl->fpGenFramebuffers(1, &gl->fbo);
    gl->fpGenBuffers(1, &gl->push_ubo);
    memset(zero_push, 0, sizeof(zero_push));
    gl->fpBindBuffer(GL_UNIFORM_BUFFER, gl->push_ubo);
    gl->fpBufferData(GL_UNIFORM_BUFFER, SAGE_GPU_MAX_PUSH_CONSTANT_BYTES, zero_push, GL_DYNAMIC_DRAW);
    gl->fpBindBuffer(GL_UNIFORM_BUFFER, 0u);

    *out_ops = &kGlOps;
    return gl;

fail:
    gl_destroy(gl);
    return NULL;
}
