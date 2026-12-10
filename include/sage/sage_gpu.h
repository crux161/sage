/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Portable C99 GPU RHI for SAGE (Milestone 2).
 *
 * Implements SAGE's three-grade bring-up ladder behind one plain-C99 boundary
 * with zero Vulkan, OpenGL, SDL, or OS headers exposed:
 *   - Grade 1 · Ink   (CPU software + sage_jobs 32x32 tiles; 1-LSB oracle)
 *   - Grade 2 · Paper (OpenGL 3.3 Core / GLES 3.1 ESSL 310 via proc loader)
 *   - Grade 3 · Brush (Vulkan 1.2+ via dynamic/static vkGetInstanceProcAddr;
 *                      supports desktop VkSwapchainKHR and WSI-less KUMO/panvk
 *                      staged/linear presentation within a 128 MiB budget)
 */
#ifndef SAGE_GPU_H
#define SAGE_GPU_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"
#include "sage_jobs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_GPU_INVALID_HANDLE ((uint64_t)0u)
#define SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES ((uint64_t)(128u * 1024u * 1024u))
#define SAGE_GPU_AUTHORING_DEFAULT_MEMORY_BUDGET_BYTES ((uint64_t)(2048ull * 1024ull * 1024ull))
#define SAGE_GPU_MEMORY_BUDGET_UNLIMITED ((uint64_t)UINT64_MAX)
#define SAGE_GPU_MAX_COLOR_ATTACHMENTS 4u
#define SAGE_GPU_MAX_SUBPASSES 4u
#define SAGE_GPU_MAX_PUSH_CONSTANT_BYTES 128u
#define SAGE_GPU_MAX_BINDINGS 20u /* M25: the PBR pipeline uses 17 (3 UBOs + 14 textures) */
#define SAGE_GPU_MAX_VERTEX_ATTRIBUTES 8u

typedef enum SageGpuBudgetProfile {
    SAGE_BUDGET_KUMO_128M = 0, /* Strict 128 MiB deployment cap (KUMO / mobile default) */
    SAGE_BUDGET_AUTHORING = 1, /* Desktop authoring profile (2 GiB default + expanded pools) */
    SAGE_BUDGET_UNLIMITED = 2  /* Unbounded desktop authoring (no hard allocation cap) */
} SageGpuBudgetProfile;

typedef void (*SageGpuProcAddress)(void);

typedef enum SageGpuBackend {
    SAGE_GPU_BACKEND_AUTO = 0,
    SAGE_GPU_BACKEND_INK = 1,    /* Grade 1: CPU software tile rasterizer */
    SAGE_GPU_BACKEND_GL = 2,     /* Grade 2: OpenGL 3.3 Core / GLES 3.1 */
    SAGE_GPU_BACKEND_VULKAN = 3  /* Grade 3: Vulkan 1.2+ (MoltenVK / Lavapipe / panvk) */
} SageGpuBackend;

const char* sage_gpu_backend_name(SageGpuBackend backend);

typedef enum SageGpuPresentMode {
    SAGE_GPU_PRESENT_OFFSCREEN = 0, /* WSI-less linear/staged target (KUMO / headless) */
    SAGE_GPU_PRESENT_SWAPCHAIN = 1  /* Zero-copy desktop swapchain / default FBO */
} SageGpuPresentMode;

typedef enum SageGpuFormat {
    SAGE_GPU_FORMAT_UNDEFINED = 0,
    SAGE_GPU_FORMAT_RGBA8_UNORM = 1,
    SAGE_GPU_FORMAT_BGRA8_UNORM = 2,
    SAGE_GPU_FORMAT_RGBA16_FLOAT = 3,
    SAGE_GPU_FORMAT_D24_UNORM_S8_UINT = 4,
    SAGE_GPU_FORMAT_D32_FLOAT = 5,
    SAGE_GPU_FORMAT_ASTC_4x4_UNORM = 6,
    SAGE_GPU_FORMAT_ASTC_6x6_UNORM = 7,
    SAGE_GPU_FORMAT_ASTC_8x8_UNORM = 8,
    SAGE_GPU_FORMAT_BC1_UNORM = 9,
    SAGE_GPU_FORMAT_BC3_UNORM = 10,
    SAGE_GPU_FORMAT_BC5_UNORM = 11,
    SAGE_GPU_FORMAT_BC7_UNORM = 12,
    SAGE_GPU_FORMAT_RGBA32_FLOAT = 13 /* M25: sampled data textures (texelFetch only; not filterable on Mali/GLES) */
} SageGpuFormat;

typedef enum SageGpuBufferUsage {
    SAGE_GPU_BUFFER_VERTEX = 1u << 0,
    SAGE_GPU_BUFFER_INDEX = 1u << 1,
    SAGE_GPU_BUFFER_UNIFORM = 1u << 2,
    SAGE_GPU_BUFFER_STORAGE = 1u << 3,
    SAGE_GPU_BUFFER_TRANSFER_SRC = 1u << 4,
    SAGE_GPU_BUFFER_TRANSFER_DST = 1u << 5,
    SAGE_GPU_BUFFER_ACCEL_INPUT = 1u << 6
} SageGpuBufferUsage;

typedef enum SageGpuMemoryUsage {
    SAGE_GPU_MEMORY_DEVICE_LOCAL = 0,
    SAGE_GPU_MEMORY_HOST_VISIBLE = 1 /* Always coherent (Normal-NC on KUMO) */
} SageGpuMemoryUsage;

typedef enum SageGpuTextureUsage {
    SAGE_GPU_TEXTURE_SAMPLED = 1u << 0,
    SAGE_GPU_TEXTURE_COLOR_ATTACHMENT = 1u << 1,
    SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT = 1u << 2,
    SAGE_GPU_TEXTURE_STORAGE = 1u << 3,
    SAGE_GPU_TEXTURE_TRANSFER_SRC = 1u << 4,
    SAGE_GPU_TEXTURE_TRANSFER_DST = 1u << 5,
    SAGE_GPU_TEXTURE_TRANSIENT = 1u << 6,   /* Mali tile-local LAZY_ALLOCATED hint */
    SAGE_GPU_TEXTURE_LINEAR_HOST = 1u << 7  /* Linear host-visible tiling hint (KUMO) */
} SageGpuTextureUsage;

typedef enum SageGpuFilter {
    SAGE_GPU_FILTER_NEAREST = 0,
    SAGE_GPU_FILTER_LINEAR = 1
} SageGpuFilter;

typedef enum SageGpuAddressMode {
    SAGE_GPU_ADDRESS_CLAMP_TO_EDGE = 0,
    SAGE_GPU_ADDRESS_REPEAT = 1,
    SAGE_GPU_ADDRESS_MIRRORED_REPEAT = 2
} SageGpuAddressMode;

typedef enum SageGpuShaderStage {
    SAGE_GPU_STAGE_VERTEX = 1u << 0,
    SAGE_GPU_STAGE_FRAGMENT = 1u << 1,
    SAGE_GPU_STAGE_COMPUTE = 1u << 2
} SageGpuShaderStage;

typedef enum SageGpuLoadOp {
    SAGE_GPU_LOAD_OP_LOAD = 0,
    SAGE_GPU_LOAD_OP_CLEAR = 1,
    SAGE_GPU_LOAD_OP_DONT_CARE = 2
} SageGpuLoadOp;

typedef enum SageGpuStoreOp {
    SAGE_GPU_STORE_OP_STORE = 0,
    SAGE_GPU_STORE_OP_DONT_CARE = 1
} SageGpuStoreOp;

typedef enum SageGpuTopology {
    SAGE_GPU_TOPOLOGY_TRIANGLE_LIST = 0,
    SAGE_GPU_TOPOLOGY_TRIANGLE_STRIP = 1,
    SAGE_GPU_TOPOLOGY_LINE_LIST = 2
} SageGpuTopology;

typedef enum SageGpuCullMode {
    SAGE_GPU_CULL_NONE = 0,
    SAGE_GPU_CULL_BACK = 1,
    SAGE_GPU_CULL_FRONT = 2
} SageGpuCullMode;

typedef enum SageGpuCompareOp {
    SAGE_GPU_COMPARE_ALWAYS = 0,
    SAGE_GPU_COMPARE_LESS = 1,
    SAGE_GPU_COMPARE_LESS_OR_EQUAL = 2,
    SAGE_GPU_COMPARE_GREATER = 3,
    SAGE_GPU_COMPARE_EQUAL = 4
} SageGpuCompareOp;

typedef enum SageGpuIndexType {
    SAGE_GPU_INDEX_UINT16 = 0,
    SAGE_GPU_INDEX_UINT32 = 1
} SageGpuIndexType;

/* Opaque generational resource handles. */
typedef uint64_t SageGpuBuffer;
typedef uint64_t SageGpuTexture;
typedef uint64_t SageGpuSampler;
typedef uint64_t SageGpuShader;
typedef uint64_t SageGpuRenderPass;
typedef uint64_t SageGpuPipeline;
typedef uint64_t SageGpuSwapchain;
typedef uint64_t SageGpuAccelStruct;

typedef struct SageGpuDevice SageGpuDevice;

/*
 * CPU Ink fragment callback used when a shader runs on Grade 1 (Ink).
 * Coordinates use bottom-left origin matching Eshi Ink and OpenGL gl_FragCoord:
 * x in [0.5, width - 0.5], y in [0.5, height - 0.5] (y=height-0.5 is top row).
 */
typedef void (*SageGpuInkFragmentFn)(float out_rgba[4],
                                     float frag_x,
                                     float frag_y,
                                     float resolution_x,
                                     float resolution_y,
                                     const void* push_constants,
                                     uint32_t push_constant_size,
                                     const void* user_data);

/*
 * CPU Ink compute workgroup callback for Grade 1 (Ink) compute dispatch.
 * Dispatched across sage_jobs worker threads once per (group_x, group_y, group_z).
 */
typedef void (*SageGpuInkComputeFn)(uint32_t group_x,
                                    uint32_t group_y,
                                    uint32_t group_z,
                                    void* const* storage_buffers,
                                    const uint64_t* storage_sizes,
                                    uint32_t storage_count,
                                    const void* push_constants,
                                    uint32_t push_constant_size,
                                    const void* user_data);

/*
 * Host hooks provided by SagePlatform (SDL3 on desktop, static ICD/View on
 * KUMO, or NULL for headless Ink / direct Vulkan loader probing).
 */
typedef struct SageGpuHostHooks {
    void* user_data;
    SageGpuProcAddress (*get_vk_proc_addr)(void* user_data,
                                           void* vk_instance,
                                           const char* name);
    const char* const* (*get_vk_instance_extensions)(void* user_data,
                                                     uint32_t* out_count);
    SageResult (*create_vk_surface)(void* user_data,
                                    void* vk_instance,
                                    uint64_t* out_surface);
    void (*destroy_vk_surface)(void* user_data,
                               void* vk_instance,
                               uint64_t surface);
    SageGpuProcAddress (*get_gl_proc_addr)(void* user_data, const char* name);
    SageResult (*gl_make_current)(void* user_data);
    SageResult (*gl_swap_buffers)(void* user_data);
    void (*get_drawable_size)(void* user_data, int32_t* out_width, int32_t* out_height);
} SageGpuHostHooks;

typedef struct SageGpuDeviceConfig {
    SageGpuBackend preferred_backend;
    SageGpuPresentMode present_mode;
    int32_t surface_width;
    int32_t surface_height;
    int32_t vsync; /* 1 = FIFO/VSync on, 0 = immediate/VSync off */
    int32_t enable_validation;
    /* Hard memory budget in bytes; 0 selects profile default (128 MiB for KUMO, 2 GiB for AUTHORING). */
    uint64_t memory_budget_bytes;
    SageJobPool* job_pool; /* Optional worker pool for Grade 1 Ink tile shading. */
    SageGpuHostHooks host;
    /* S1 authoring budget & configurable pool ceilings (0 = profile default). */
    SageGpuBudgetProfile budget_profile;
    uint64_t warning_budget_bytes; /* Non-fatal telemetry warning threshold (e.g., 128 MiB target). */
    uint32_t max_buffers;
    uint32_t max_textures;
    uint32_t max_shaders;
    uint32_t max_pipelines;
} SageGpuDeviceConfig;

typedef struct SageGpuInfo {
    SageGpuBackend backend;
    SageGpuPresentMode present_mode;
    char device_name[128];
    char api_version[64];
    uint64_t memory_budget_bytes;
    uint64_t memory_used_bytes;
    int32_t swapchain_width;
    int32_t swapchain_height;
    int32_t is_gles;
    int32_t has_compute;
    int32_t has_astc;
    int32_t has_fp16;
    int32_t has_ray_query; /* VK_KHR_ray_query / Metal 3 HW RTU readiness (M13) */
    double last_gpu_time_ms;
    SageGpuBudgetProfile budget_profile;
    uint64_t warning_budget_bytes;
    int32_t warning_budget_exceeded; /* 1 when warning_budget_bytes > 0 && used > warning */
} SageGpuInfo;

/* Secondary/explicit swapchain descriptor for multi-window authoring hosts. */
typedef struct SageGpuSwapchainDesc {
    int32_t width;
    int32_t height;
    int32_t vsync;
    SageGpuHostHooks host; /* Per-window surface/context callbacks. */
} SageGpuSwapchainDesc;

/*
 * Opaque Vulkan 1.2+ interop handles (zero <vulkan/vulkan.h> dependency).
 * Allows an external UI host (e.g., Dear ImGui imgui_impl_vulkan) to share
 * SAGE's VkDevice, sample offscreen viewports with zero CPU readback, and
 * composite UI inside SAGE's primary swapchain pass.
 */
typedef struct SageGpuVkInteropInfo {
    void* instance;              /* VkInstance */
    void* physical_device;       /* VkPhysicalDevice */
    void* device;                /* VkDevice */
    void* graphics_queue;        /* VkQueue */
    uint32_t queue_family_index;
    uint32_t api_version;        /* Packed Vulkan API version */
    uint64_t descriptor_pool;    /* VkDescriptorPool */
    uint64_t pipeline_cache;     /* VkPipelineCache */
    void* active_command_buffer; /* VkCommandBuffer (non-NULL during active frame) */
    uint64_t active_render_pass; /* VkRenderPass (non-NULL during active render pass) */
    int32_t swapchain_vk_format; /* Primary swapchain VkFormat */
    uint32_t swapchain_image_count;
} SageGpuVkInteropInfo;

typedef struct SageGpuVkTextureInteropInfo {
    uint64_t image;         /* VkImage */
    uint64_t image_view;    /* VkImageView */
    int32_t vk_format;      /* VkFormat */
    int32_t current_layout; /* VkImageLayout (5 = SHADER_READ_ONLY_OPTIMAL) */
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels;
} SageGpuVkTextureInteropInfo;

typedef struct SageGpuVkSamplerInteropInfo {
    uint64_t sampler; /* VkSampler */
} SageGpuVkSamplerInteropInfo;

/* Native command-buffer callback executed inside the currently open render pass. */
typedef void (*SageGpuNativePassHookFn)(SageGpuDevice* device,
                                        void* native_command_buffer,
                                        uint64_t native_render_pass,
                                        int32_t width,
                                        int32_t height,
                                        void* user_data);

typedef struct SageGpuBufferDesc {
    uint64_t size_bytes;
    uint32_t usage; /* Bitmask of SageGpuBufferUsage. */
    SageGpuMemoryUsage memory;
    const void* initial_data;
} SageGpuBufferDesc;

typedef struct SageGpuTextureDesc {
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels; /* 0 selects 1. */
    SageGpuFormat format;
    uint32_t usage; /* Bitmask of SageGpuTextureUsage. */
} SageGpuTextureDesc;

typedef struct SageGpuSamplerDesc {
    SageGpuFilter min_filter;
    SageGpuFilter mag_filter;
    SageGpuFilter mip_filter;
    SageGpuAddressMode address_u;
    SageGpuAddressMode address_v;
    SageGpuAddressMode address_w;
} SageGpuSamplerDesc;

typedef struct SageGpuShaderDesc {
    SageGpuShaderStage stage;
    const char* entry_point; /* NULL selects "main". */
    /* Precompiled SPIR-V bytecode (Vulkan 1.1/1.2). */
    const uint32_t* spirv_words;
    size_t spirv_word_count;
    /* Desktop OpenGL 3.3 Core GLSL source (optional). */
    const char* glsl330_source;
    /* OpenGL ES 3.1 ESSL 310 source (optional). */
    const char* essl310_source;
    /* CPU Ink fragment/compute callbacks (optional, Grade 1 Ink). */
    SageGpuInkFragmentFn ink_fragment_fn;
    SageGpuInkComputeFn ink_compute_fn;
    const void* ink_user_data;
} SageGpuShaderDesc;

typedef struct SageGpuAttachmentDesc {
    SageGpuFormat format;
    SageGpuLoadOp load_op;
    SageGpuStoreOp store_op;
    int32_t is_swapchain;
    int32_t is_transient; /* Mali tile-local transient attachment hint. */
} SageGpuAttachmentDesc;

typedef struct SageGpuSubpassDesc {
    uint32_t color_attachment_count;
    uint32_t color_attachments[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    uint32_t input_attachment_count;
    uint32_t input_attachments[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    int32_t has_depth_attachment;
} SageGpuSubpassDesc;

typedef struct SageGpuRenderPassDesc {
    uint32_t color_attachment_count;
    SageGpuAttachmentDesc color_attachments[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    int32_t has_depth_attachment;
    SageGpuAttachmentDesc depth_attachment;
    /* 0 subpasses creates a default single subpass referencing all attachments. */
    uint32_t subpass_count;
    SageGpuSubpassDesc subpasses[SAGE_GPU_MAX_SUBPASSES];
} SageGpuRenderPassDesc;

typedef struct SageGpuVertexAttribute {
    uint32_t location;
    uint32_t offset_bytes;
    uint32_t component_count; /* 1..4 float32 components. */
} SageGpuVertexAttribute;

typedef struct SageGpuGraphicsPipelineDesc {
    SageGpuShader vertex_shader;
    SageGpuShader fragment_shader;
    SageGpuRenderPass render_pass;
    uint32_t subpass_index;
    SageGpuTopology topology;
    SageGpuCullMode cull_mode;
    int32_t depth_test;
    int32_t depth_write;
    SageGpuCompareOp depth_compare;
    int32_t blend_enable;
    int32_t color_write_disable; /* 1 = VK_COLOR_COMPONENT_FLAG_BITS_NONE / glColorMask(FALSE) for depth pre-pass */
    uint32_t push_constant_size; /* 0..SAGE_GPU_MAX_PUSH_CONSTANT_BYTES. */
    uint32_t vertex_stride_bytes;
    uint32_t vertex_attribute_count;
    SageGpuVertexAttribute vertex_attributes[SAGE_GPU_MAX_VERTEX_ATTRIBUTES];
    uint32_t uniform_buffer_count;
    uint32_t sampled_texture_count;
    /* Optional shader storage Buffers, bound after UBOs and sampled textures
     * (binding = uniform_buffer_count + sampled_texture_count + i). Vulkan
     * compute-path backends only; GL 3.3 pipelines reject nonzero counts. */
    uint32_t storage_buffer_count;
} SageGpuGraphicsPipelineDesc;

typedef struct SageGpuComputePipelineDesc {
    SageGpuShader compute_shader;
    uint32_t push_constant_size;
    uint32_t storage_buffer_count;
    uint32_t accel_struct_count; /* 0 = SSBOs at 0..N-1; 1 = TLAS at binding 0, SSBOs at 1..N */
} SageGpuComputePipelineDesc;

typedef struct SageGpuClearValue {
    float color[4];
    float depth;
    uint32_t stencil;
} SageGpuClearValue;

typedef struct SageGpuRenderPassBegin {
    SageGpuRenderPass render_pass;
    /* Set use_swapchain=1 for zero-copy swapchain/default-FBO rendering. */
    int32_t use_swapchain;
    uint32_t color_texture_count;
    SageGpuTexture color_textures[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    SageGpuTexture depth_texture;
    SageGpuClearValue color_clears[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    SageGpuClearValue depth_clear;
    int32_t width;
    int32_t height;
    /* Optional explicit swapchain handle (0 = primary device swapchain). */
    SageGpuSwapchain swapchain;
} SageGpuRenderPassBegin;

/* =========================================================================
 * Device Lifecycle
 * =========================================================================*/
SageGpuDeviceConfig sage_gpu_device_config_default(void);
SageGpuDevice* sage_gpu_device_create(const SageGpuDeviceConfig* config);
void sage_gpu_device_destroy(SageGpuDevice* device);
void sage_gpu_device_info(const SageGpuDevice* device, SageGpuInfo* out_info);
SageResult sage_gpu_device_wait_idle(SageGpuDevice* device);

/* Resizes the primary swapchain (or offscreen viewport dimensions) and updates V-Sync. */
SageResult sage_gpu_swapchain_resize(SageGpuDevice* device,
                                     int32_t width,
                                     int32_t height,
                                     int32_t vsync);

/* Explicit multi-swapchain management for multi-window authoring hosts. */
SageResult sage_gpu_swapchain_create(SageGpuDevice* device,
                                     const SageGpuSwapchainDesc* desc,
                                     SageGpuSwapchain* out_swapchain);
SageResult sage_gpu_swapchain_resize_handle(SageGpuDevice* device,
                                            SageGpuSwapchain swapchain,
                                            int32_t width,
                                            int32_t height,
                                            int32_t vsync);
void sage_gpu_swapchain_destroy(SageGpuDevice* device, SageGpuSwapchain swapchain);
SageResult sage_gpu_swapchain_get_size(const SageGpuDevice* device,
                                       SageGpuSwapchain swapchain,
                                       int32_t* out_width,
                                       int32_t* out_height);

/* Opaque Vulkan interop queries (return SAGE_ERR_NOT_FOUND on non-Vulkan backends). */
SageResult sage_gpu_vk_get_interop_info(const SageGpuDevice* device,
                                        SageGpuVkInteropInfo* out_info);
SageResult sage_gpu_vk_get_texture_interop(const SageGpuDevice* device,
                                           SageGpuTexture texture,
                                           SageGpuVkTextureInteropInfo* out_info);
SageResult sage_gpu_vk_get_sampler_interop(const SageGpuDevice* device,
                                           SageGpuSampler sampler,
                                           SageGpuVkSamplerInteropInfo* out_info);
/* Ensures an offscreen texture is in SHADER_READ_ONLY_OPTIMAL for external UI sampling. */
SageResult sage_gpu_texture_transition_for_sampling(SageGpuDevice* device,
                                                    SageGpuTexture texture);
/* Invokes a native host draw hook inside the currently open render pass. */
SageResult sage_gpu_cmd_invoke_native_pass_hook(SageGpuDevice* device,
                                                SageGpuNativePassHookFn hook,
                                                void* user_data);

/* =========================================================================
 * Resource Creation / Destruction
 * =========================================================================*/
SageResult sage_gpu_buffer_create(SageGpuDevice* device,
                                  const SageGpuBufferDesc* desc,
                                  SageGpuBuffer* out_buffer);
void sage_gpu_buffer_destroy(SageGpuDevice* device, SageGpuBuffer buffer);
SageResult sage_gpu_buffer_upload(SageGpuDevice* device,
                                  SageGpuBuffer buffer,
                                  uint64_t offset_bytes,
                                  const void* data,
                                  uint64_t size_bytes);
SageResult sage_gpu_buffer_readback(SageGpuDevice* device,
                                    SageGpuBuffer buffer,
                                    uint64_t offset_bytes,
                                    void* out_data,
                                    uint64_t size_bytes);

SageResult sage_gpu_texture_create(SageGpuDevice* device,
                                   const SageGpuTextureDesc* desc,
                                   SageGpuTexture* out_texture);
void sage_gpu_texture_destroy(SageGpuDevice* device, SageGpuTexture texture);
SageResult sage_gpu_texture_upload(SageGpuDevice* device,
                                   SageGpuTexture texture,
                                   const void* data,
                                   size_t size_bytes);
/* Uploads a single precomputed mip level (e.g. convolved GGX IBL radiance) without regenerating mips. */
SageResult sage_gpu_texture_upload_mip(SageGpuDevice* device,
                                       SageGpuTexture texture,
                                       uint32_t mip_level,
                                       const void* data,
                                       size_t size_bytes);
/*
 * Reads back a texture into a caller-owned top-down RGBA8 buffer.
 * Used for KUMO WSI-less View VMO / NativeExchange staging and headless
 * 1-LSB golden-image parity tests; zero-copy desktop swapchain presentation
 * never calls this.
 */
SageResult sage_gpu_texture_readback_rgba8(SageGpuDevice* device,
                                           SageGpuTexture texture,
                                           uint8_t* out_rgba,
                                           int32_t stride_bytes);

SageResult sage_gpu_sampler_create(SageGpuDevice* device,
                                   const SageGpuSamplerDesc* desc,
                                   SageGpuSampler* out_sampler);
void sage_gpu_sampler_destroy(SageGpuDevice* device, SageGpuSampler sampler);

SageResult sage_gpu_shader_create(SageGpuDevice* device,
                                  const SageGpuShaderDesc* desc,
                                  SageGpuShader* out_shader);
void sage_gpu_shader_destroy(SageGpuDevice* device, SageGpuShader shader);

SageResult sage_gpu_render_pass_create(SageGpuDevice* device,
                                       const SageGpuRenderPassDesc* desc,
                                       SageGpuRenderPass* out_pass);
void sage_gpu_render_pass_destroy(SageGpuDevice* device, SageGpuRenderPass pass);

SageResult sage_gpu_graphics_pipeline_create(SageGpuDevice* device,
                                             const SageGpuGraphicsPipelineDesc* desc,
                                             SageGpuPipeline* out_pipeline);
SageResult sage_gpu_compute_pipeline_create(SageGpuDevice* device,
                                            const SageGpuComputePipelineDesc* desc,
                                            SageGpuPipeline* out_pipeline);
void sage_gpu_pipeline_destroy(SageGpuDevice* device, SageGpuPipeline pipeline);

/* =========================================================================
 * Frame & Command Recording
 * =========================================================================*/
SageResult sage_gpu_frame_begin(SageGpuDevice* device);
SageResult sage_gpu_cmd_begin_render_pass(SageGpuDevice* device,
                                          const SageGpuRenderPassBegin* begin_info);
SageResult sage_gpu_cmd_next_subpass(SageGpuDevice* device);
SageResult sage_gpu_cmd_end_render_pass(SageGpuDevice* device);

SageResult sage_gpu_cmd_set_viewport(SageGpuDevice* device,
                                     float x,
                                     float y,
                                     float width,
                                     float height);
SageResult sage_gpu_cmd_set_scissor(SageGpuDevice* device,
                                    int32_t x,
                                    int32_t y,
                                    int32_t width,
                                    int32_t height);
SageResult sage_gpu_cmd_bind_pipeline(SageGpuDevice* device, SageGpuPipeline pipeline);
SageResult sage_gpu_cmd_push_constants(SageGpuDevice* device,
                                       const void* data,
                                       uint32_t size_bytes);
SageResult sage_gpu_cmd_bind_vertex_buffer(SageGpuDevice* device,
                                           SageGpuBuffer buffer,
                                           uint64_t offset_bytes);
SageResult sage_gpu_cmd_bind_index_buffer(SageGpuDevice* device,
                                          SageGpuBuffer buffer,
                                          uint64_t offset_bytes,
                                          SageGpuIndexType index_type);
SageResult sage_gpu_cmd_bind_storage_buffer(SageGpuDevice* device,
                                            uint32_t binding,
                                            SageGpuBuffer buffer);
SageResult sage_gpu_cmd_bind_uniform_buffer(SageGpuDevice* device,
                                            uint32_t binding,
                                            SageGpuBuffer buffer);
SageResult sage_gpu_cmd_bind_texture(SageGpuDevice* device,
                                     uint32_t binding,
                                     SageGpuTexture texture,
                                     SageGpuSampler sampler);

SageResult sage_gpu_cmd_draw(SageGpuDevice* device,
                             uint32_t vertex_count,
                             uint32_t instance_count,
                             uint32_t first_vertex,
                             uint32_t first_instance);
SageResult sage_gpu_cmd_draw_indexed(SageGpuDevice* device,
                                     uint32_t index_count,
                                     uint32_t instance_count,
                                     uint32_t first_index,
                                     int32_t vertex_offset,
                                     uint32_t first_instance);
SageResult sage_gpu_cmd_dispatch(SageGpuDevice* device,
                                 uint32_t group_count_x,
                                 uint32_t group_count_y,
                                 uint32_t group_count_z);
/* Explicit shader-write -> shader-read/write/host-read memory barrier. */
SageResult sage_gpu_cmd_memory_barrier(SageGpuDevice* device);

/* Hardware ray-tracing BLAS+TLAS build & binding (VK_KHR_acceleration_structure / ray_query). */
SageResult sage_gpu_tlas_build_triangles(SageGpuDevice* device,
                                         SageGpuBuffer vertex_buffer,
                                         uint32_t vertex_count,
                                         uint32_t vertex_stride_bytes,
                                         SageGpuBuffer index_buffer,
                                         uint32_t triangle_count,
                                         SageGpuAccelStruct* out_tlas,
                                         uint64_t* out_gpu_bytes);
void sage_gpu_tlas_destroy(SageGpuDevice* device, SageGpuAccelStruct tlas);
SageResult sage_gpu_cmd_bind_accel_struct(SageGpuDevice* device,
                                          uint32_t binding,
                                          SageGpuAccelStruct tlas);

/* Submits commands; presents immediately if swapchain mode is active. */
SageResult sage_gpu_frame_end(SageGpuDevice* device);

/*
 * Persistent pipeline binary cache hooks (VkPipelineCache on Vulkan 1.2+;
 * safe no-op on GL/Ink). Lets games serialize/restore compiled PSOs across
 * runs to eliminate shader compile hitches.
 */
SageResult sage_gpu_pipeline_cache_load(SageGpuDevice* device,
                                        const void* data,
                                        size_t size_bytes);
SageResult sage_gpu_pipeline_cache_save(SageGpuDevice* device,
                                        void* out_data,
                                        size_t capacity_bytes,
                                        size_t* out_size_bytes);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_GPU_H */
