/*
 * Pure C99 Tile-Friendly 3D PBR Renderer (sage_render3d — Milestone 4).
 * Zero OS / SDL / fopen dependencies; runs on Vulkan 1.2 (MoltenVK / panvk),
 * OpenGL 3.3 Core / GLES 3.1, and Grade 1 Ink (CPU fallback).
 */
#include "sage/sage_render3d.h"
#include "sage/sage_probe.h"

#include <math.h>
#include <string.h>

#define SAGE_R3D_PI 3.14159265358979323846f
#define SAGE_R3D_MAX_SUBMITTED 2048u
#define SAGE_R3D_MAX_BATCH_UBOS 768u
#define SAGE_R3D_MAX_FRAME_MATERIALS 64u

static void quat_rot_v3(const float q[4], const float v[3], float out[3]);

/* =========================================================================
 * Pure-C99 3D Math & 6-Plane Frustum Culling
 * =========================================================================*/
static void v3_sub(const float a[3], const float b[3], float o[3]) {
    o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
}
static float v3_dot(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
static void v3_cross(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}
static void v3_norm(float v[3]) {
    float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-6f) {
        float inv = 1.0f / len;
        v[0] *= inv; v[1] *= inv; v[2] *= inv;
    }
}

/* M24: shortest-arc rotation from direction `a` to `b` (rows), used to rotate
 * the baked sun-bounce L1 SH into the current sun frame. */
static void r3d_probe_shortest_arc(const float a_in[3], const float b_in[3], float R[3][3]) {
    float a[3] = { a_in[0], a_in[1], a_in[2] };
    float b[3] = { b_in[0], b_in[1], b_in[2] };
    float v[3];
    float c, s;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) R[i][j] = (i == j) ? 1.0f : 0.0f;
    }
    if (!(a[0] * a[0] + a[1] * a[1] + a[2] * a[2] > 1e-12f) ||
        !(b[0] * b[0] + b[1] * b[1] + b[2] * b[2] > 1e-12f)) {
        return;
    }
    v3_norm(a);
    v3_norm(b);
    c = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    v3_cross(a, b, v);
    s = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (s < 1e-6f) {
        if (c > 0.0f) return;
        {
            float axis[3] = { 1.0f, 0.0f, 0.0f };
            if (fabsf(a[0]) > 0.9f) { axis[0] = 0.0f; axis[1] = 1.0f; }
            v3_cross(a, axis, v);
            v3_norm(v);
        }
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                R[i][j] = 2.0f * v[i] * v[j] - (i == j ? 1.0f : 0.0f);
            }
        }
        return;
    }
    {
        float vx[3][3];
        float t = (1.0f - c) / (s * s);
        vx[0][0] = 0.0f;   vx[0][1] = -v[2]; vx[0][2] = v[1];
        vx[1][0] = v[2];   vx[1][1] = 0.0f;  vx[1][2] = -v[0];
        vx[2][0] = -v[1];  vx[2][1] = v[0];  vx[2][2] = 0.0f;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                float vx2 = vx[i][0] * vx[0][j] + vx[i][1] * vx[1][j] + vx[i][2] * vx[2][j];
                R[i][j] = (i == j ? 1.0f : 0.0f) + vx[i][j] + vx2 * t;
            }
        }
    }
}

void sage_mat4_identity(SageMat4* out) {
    memset(out->m, 0, sizeof(out->m));
    out->m[0] = out->m[5] = out->m[10] = out->m[15] = 1.0f;
}

void sage_mat4_mul(const SageMat4* a, const SageMat4* b, SageMat4* out) {
    SageMat4 r;
    int c, row, k;
    for (c = 0; c < 4; ++c) {
        for (row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (k = 0; k < 4; ++k) {
                sum += a->m[k * 4 + row] * b->m[c * 4 + k];
            }
            r.m[c * 4 + row] = sum;
        }
    }
    *out = r;
}

void sage_mat4_look_at(const float eye[3],
                       const float target[3],
                       const float up[3],
                       SageMat4* out) {
    float f[3], s[3], u[3];
    v3_sub(target, eye, f);
    v3_norm(f);
    v3_cross(f, up, s);
    v3_norm(s);
    v3_cross(s, f, u);

    sage_mat4_identity(out);
    out->m[0] = s[0];  out->m[4] = s[1];  out->m[8]  = s[2];
    out->m[1] = u[0];  out->m[5] = u[1];  out->m[9]  = u[2];
    out->m[2] = -f[0]; out->m[6] = -f[1]; out->m[10] = -f[2];
    out->m[12] = -v3_dot(s, eye);
    out->m[13] = -v3_dot(u, eye);
    out->m[14] =  v3_dot(f, eye);
}

void sage_mat4_perspective(float fov_y_radians,
                           float aspect,
                           float z_near,
                           float z_far,
                           int flip_y_vulkan,
                           int zero_to_one_z,
                           SageMat4* out) {
    float f = 1.0f / tanf(0.5f * fov_y_radians);
    memset(out->m, 0, sizeof(out->m));
    out->m[0] = f / (aspect > 1e-4f ? aspect : 1.0f);
    out->m[5] = flip_y_vulkan ? -f : f;
    out->m[11] = -1.0f;
    if (zero_to_one_z) {
        out->m[10] = z_far / (z_near - z_far);
        out->m[14] = (z_far * z_near) / (z_near - z_far);
    } else {
        out->m[10] = (z_far + z_near) / (z_near - z_far);
        out->m[14] = (2.0f * z_far * z_near) / (z_near - z_far);
    }
}

void sage_mat4_ortho(float left,
                     float right,
                     float bottom,
                     float top,
                     float z_near,
                     float z_far,
                     int flip_y_vulkan,
                     int zero_to_one_z,
                     SageMat4* out) {
    float rl = right - left;
    float tb = top - bottom;
    float fn = z_far - z_near;
    memset(out->m, 0, sizeof(out->m));
    out->m[0] = 2.0f / rl;
    out->m[5] = flip_y_vulkan ? (-2.0f / tb) : (2.0f / tb);
    out->m[12] = -(right + left) / rl;
    out->m[13] = flip_y_vulkan ? ((top + bottom) / tb) : (-(top + bottom) / tb);
    out->m[15] = 1.0f;
    if (zero_to_one_z) {
        out->m[10] = -1.0f / fn;
        out->m[14] = -z_near / fn;
    } else {
        out->m[10] = -2.0f / fn;
        out->m[14] = -(z_far + z_near) / fn;
    }
}

static void normalize_plane(float p[4]) {
    float len = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    if (len > 1e-6f) {
        float inv = 1.0f / len;
        p[0] *= inv; p[1] *= inv; p[2] *= inv; p[3] *= inv;
    }
}

void sage_frustum_extract(const SageMat4* vp, int zero_to_one_z, SageFrustum3D* out) {
    /* Rows of column-major matrix vp: row r = (m[0+r], m[4+r], m[8+r], m[12+r]) */
    const float* m = vp->m;
    int i;
    for (i = 0; i < 4; ++i) {
        float r0 = m[i * 4 + 0];
        float r1 = m[i * 4 + 1];
        float r2 = m[i * 4 + 2];
        float r3 = m[i * 4 + 3];
        out->planes[0][i] = r3 + r0; /* Left */
        out->planes[1][i] = r3 - r0; /* Right */
        out->planes[2][i] = r3 + r1; /* Bottom */
        out->planes[3][i] = r3 - r1; /* Top */
        out->planes[4][i] = zero_to_one_z ? r2 : (r3 + r2); /* Near */
        out->planes[5][i] = r3 - r2; /* Far */
    }
    for (i = 0; i < 6; ++i) normalize_plane(out->planes[i]);
}

int sage_frustum_intersects_aabb(const SageFrustum3D* frustum,
                                 const float aabb_min[3],
                                 const float aabb_max[3]) {
    int i;
    for (i = 0; i < 6; ++i) {
        const float* p = frustum->planes[i];
        float px = (p[0] >= 0.0f) ? aabb_max[0] : aabb_min[0];
        float py = (p[1] >= 0.0f) ? aabb_max[1] : aabb_min[1];
        float pz = (p[2] >= 0.0f) ? aabb_max[2] : aabb_min[2];
        if (p[0] * px + p[1] * py + p[2] * pz + p[3] < 0.0f) {
            return 0;
        }
    }
    return 1;
}

/* =========================================================================
 * GPU Uniform / Instance / Debug Vertex Layouts (std140 matched to shaders)
 * =========================================================================*/
typedef struct SageR3DPointLightGpu {
    float pos_radius[4];
    float color_int[4];
} SageR3DPointLightGpu;

typedef struct SageR3DFrameUbo {
    float view_proj[16];
    float light_vp[16];
    float camera_pos[4];
    float sun_dir_bias[4];
    float sun_color_int[4];
    float sky_zenith[4];
    float sky_horizon[4];
    float ground_color[4];
    SageR3DPointLightGpu lights[SAGE_R3D_MAX_POINT_LIGHTS];
    /* M5 atmosphere, cloud ground shadows, lightning & aerial fog */
    float fog_color_density[4];
    float cloud_shadow_params[4];
    float lightning_pos_flash[4];
    float lightning_col_storm[4];
    /* Phase A: Near shadow cascade + HDR IBL + animated rain time */
    float light_vp_near[16];
    float env_params[4]; /* x = env_intensity, y = elapsed_time_s, z = near_shadow_texel, w = env_max_mip */
    /* M16: Convolved IBL + BSDF LUT + inverse screen resolution */
    float ibl_params[4]; /* x = has_irradiance, y = has_bsdf_lut, z = inv_render_res_x, w = inv_render_res_y */
    /* M21 quality profile: x = PCF radius, y = far shadow uv scale, z = near shadow uv scale */
    float quality0[4];
    /* M21: xy = render uv scale in the HDR targets, zw = transmission background uv scale */
    float quality1[4];
    /* M24 baked probe GI & local reflection probe (matches the PBR shader). */
    float probe_grid[4];        /* xyz = probe counts, w = octahedral depth size (0 = off) */
    float probe_origin[4];      /* xyz = probe 0 position, w = blend weight */
    float probe_spacing[4];     /* xyz = probe spacing, w = normal bias */
    float probe_sky_scale[4];   /* rgb = sky relight scale */
    float probe_sun_scale[4];   /* rgb = sun relight scale */
    float probe_sun_rot0[4];    /* sun L1 rotation matrix columns */
    float probe_sun_rot1[4];
    float probe_sun_rot2[4];
    float probe_refl_min[4];    /* xyz = box min, w = 1 when a local probe is active */
    float probe_refl_max[4];    /* xyz = box max, w = intensity */
    float probe_refl_capture[4];/* xyz = capture position, w = box blend weight */
    /* M25 clustered decals (matches the PBR shader). */
    float decal_grid[4];   /* xyz = cluster counts, w = 1 when decals are evaluated this frame */
    float decal_depth[4];  /* x = near, y = far, z = slices / ln(far/near), w = ln(near) */
    float decal_layout[4]; /* x = cluster header texel, y = index list texel, z = data width, w = atlas pages */
    /* Chromatic fog extinction (1/m, per channel; 0 = scalar fog) and foliage
     * distance crossfade band (start, end; end <= start disables). */
    float fog_extinction[4];
    float fol_fade[4];
} SageR3DFrameUbo;

typedef struct SageSkyGpuUbo {
    float cam_pos_fov[4];
    float cam_right_aspect[4];
    float cam_up_time[4];
    float cam_fwd_frame[4];
    float sun_dir_int[4];
    float moon_dir_int[4];
    float sun_col_stars[4];
    float sky_zenith_cov[4];
    float sky_horizon_dens[4];
    float ground_silver[4];
    float fog_col_dens[4];
    float cloud_layer[4];
    float lightning_pos_fl[4];
    float lightning_col_sd[4];
    float atmos_params[4];
    float moon_col_pad[4];
} SageSkyGpuUbo;

typedef struct SageR3DInstanceGpu {
    float pos_pad[4];
    float scale_pad[4];
    float quat[4];
    float albedo_rough[4];
    float metal_emis_ao[4];
} SageR3DInstanceGpu;

typedef struct SageR3DBatchUbo {
    SageR3DInstanceGpu inst[SAGE_R3D_MAX_INSTANCES_PER_BATCH];
} SageR3DBatchUbo;

/* M22 TAA resolve UBO (matches SageUbo0 in sage_r3d_taa.frag.s2l). */
typedef struct SageR3DTaaUbo {
    float reproject[16];
    float p0[4]; /* xy = render size, zw = output size */
    float p1[4]; /* xy = jitter uv, z = near, w = far */
    float p2[4]; /* x = GL depth, y = history valid, z = per-object motion bound */
} SageR3DTaaUbo;

/* M22 per-object motion UBO (matches SageUbo0 in sage_r3d_velocity.vert.s2l). */
typedef struct SageR3DVelocityUbo {
    float view_proj_jittered[16];
    float view_proj[16];
    float prev_view_proj[16];
} SageR3DVelocityUbo;

/* M23 depth-of-field UBO (matches SageUbo0 in sage_r3d_dof.frag.s2l). */
typedef struct SageR3DDofUbo {
    float p0[4]; /* xy = source color size (px), zw = dst size (px) */
    float p1[4]; /* xy = color uv scale, zw = depth render size (px) */
    float p2[4]; /* x = near, y = far, z = GL depth, w = max CoC radius (dst px) */
    float p3[4]; /* x = focus (m), y = aperture diameter (mm), z = focal (mm), w = sensor height (mm) */
} SageR3DDofUbo;

/* M23 motion-blur UBO (matches SageUbo0 in sage_r3d_mblur.frag.s2l). */
typedef struct SageR3DMotionBlurUbo {
    float reproj[16]; /* prev_view_proj * inverse(view_proj), unjittered */
    float p0[4];      /* xy = output size, zw = render size */
    float p1[4];      /* x = near, y = far, z = GL depth, w = shutter scale */
    float p2[4];      /* x = max blur (px), y = frame index, z = per-object motion bound */
    float p3[4];      /* xy = color uv scale */
} SageR3DMotionBlurUbo;

typedef struct SageR3DMaterialTableUbo {
    SageMaterialGpu mats[SAGE_R3D_MAX_FRAME_MATERIALS];
} SageR3DMaterialTableUbo;

typedef struct SageR3DBlurPush {
    float inv_x;
    float inv_y;
    float spread;
    float pad;
    float src_uv_x; /* M21: render size / HDR target size */
    float src_uv_y;
    float pad1;
    float pad2;
} SageR3DBlurPush;

typedef struct SageR3DSssUbo {
    float params0[4];  /* x = dir_x, y = dir_y, z = world_to_uv_scale, w = depth_falloff */
    float params1[4];  /* x = near_plane, y = far_plane, z = is_gl_ndc, w = tap_count */
    float taps[13][4]; /* rgb = Christensen-Burley weight, w = signed offset_m */
    float params2[4];  /* M21: xy = render uv scale */
} SageR3DSssUbo;

typedef struct SageR3DPostPush {
    float res_x;
    float res_y;
    float exposure;
    float bloom_threshold;
    float bloom_strength;
    float saturation;
    float vignette;
    float tonemap_mode;
    float flip_v;
    float ssao_strength; /* >0 = Vulkan [0,1] depth GTAO, <0 = GL [-1,1] depth GTAO, 0 = off */
    float near_plane;
    float far_plane;
    float src_uv_x; /* M21: render size / HDR target size */
    float src_uv_y;
    float sharpen;  /* M22: post-resolve sharpening, 0 = off */
    float pad0;
    float chromatic_aberration; /* M23: radial RGB split, 0 = off */
    float film_grain;           /* M23: 0..1 luma-weighted temporal grain */
    float letterbox_aspect;     /* M23: visible width/height, 0 = off */
    float frame_index;          /* M23: grain sequence */
    float stylized_grade;
} SageR3DPostPush;

typedef struct SageR3DDebugVert {
    float pos[3];
    float color[3];
} SageR3DDebugVert;

/* =========================================================================
 * Internal Renderer State
 * =========================================================================*/
typedef struct MeshSlot {
    int occupied;
    SageGpuBuffer vb;
    SageGpuBuffer ib;
    uint32_t vertex_count;
    uint32_t index_count;
    float aabb_min[3];
    float aabb_max[3];
} MeshSlot;

typedef struct TexSlot {
    int occupied;
    SageGpuTexture tex;
    uint32_t width;
    uint32_t height;
} TexSlot;

typedef struct SubmittedItem {
    SageMesh3D mesh;
    SageTexture3D albedo_tex;
    SageTexture3D orm_tex;
    SageTexture3D normal_tex;
    SageMaterialHandle mat_handle;
    int32_t cast_shadow;
    int32_t visible_camera;
    int32_t visible_shadow_far;
    int32_t visible_shadow_near;
    int32_t render_bucket; /* 0 = opaque, 1 = alpha-cutout, 2 = translucent, 3 = transmissive BTDF */
    int32_t has_sss;       /* 1 = opaque BSSRDF subsurface material (M17 two-tier SSS) */
    int32_t has_motion;    /* M22: prev_gpu holds the previous-frame transform */
    float cam_dist2;
    float world_center[3];
    float world_radius;
    SageR3DInstanceGpu gpu;
    SageR3DInstanceGpu prev_gpu; /* M22: previous-frame pos/scale/quat (other fields unused) */
    /* M9 instanced draw group: >1 expands inst_scratch[offset..+count) into
     * the per-mesh batches (one submitted item, many GPU instances). */
    uint32_t inst_offset;
    uint32_t inst_count;
} SubmittedItem;

struct SageRender3D {
    SageAllocator allocator;
    SageGpuDevice* gpu;
    SageGpuInfo gpu_info;
    SageRender3DConfig cfg;
    int is_vulkan;
    int is_ink;

    /* S7 opt-in authoring pick pass (triangle ID + barycentric). Populated only
     * under SAGE_BUDGET_AUTHORING / UNLIMITED; never used by runtime profiles. */
    struct SageR3dPickMesh* pick_meshes;
    uint32_t pick_mesh_count;
    uint32_t pick_mesh_capacity;

    /* GPU shaders, passes, pipelines, targets & buffers */
    SageGpuShader sh_shadow_vs, sh_shadow_fs;
    SageGpuShader sh_depth_vs;
    SageGpuShader sh_pbr_vs, sh_pbr_fs, sh_pbr_cutout_fs, sh_pbr_trans_fs;
    SageGpuShader sh_pbr_sss_diff_fs, sh_pbr_sss_spec_fs, sh_ssss_fs;
    SageGpuShader sh_blur_vs, sh_blur_fs;
    SageGpuShader sh_debug_vs, sh_debug_fs;
    SageGpuShader sh_post_vs, sh_post_fs;
    SageGpuShader sh_sky_vol_vs, sh_sky_vol_fs;
    SageGpuShader sh_sky_comp_vs, sh_sky_comp_fs;

    SageGpuRenderPass rp_sky_vol;
    SageGpuRenderPass rp_shadow;
    SageGpuRenderPass rp_hdr;
    SageGpuRenderPass rp_hdr_store_depth;
    SageGpuRenderPass rp_hdr_trans;
    SageGpuRenderPass rp_blur;
    SageGpuRenderPass rp_post;

    SageGpuPipeline pipe_sky_vol;
    SageGpuPipeline pipe_sky_comp;
    SageGpuPipeline pipe_shadow;
    SageGpuPipeline pipe_depth_prepass;
    SageGpuPipeline pipe_pbr;
    SageGpuPipeline pipe_pbr_prepass;
    SageGpuPipeline pipe_pbr_cutout;
    SageGpuPipeline pipe_pbr_translucent;
    SageGpuPipeline pipe_pbr_transmissive;
    SageGpuPipeline pipe_pbr_sss_diff;
    SageGpuPipeline pipe_pbr_sss_spec;
    SageGpuPipeline pipe_ssss;
    SageGpuPipeline pipe_blur;
    SageGpuPipeline pipe_debug;
    SageGpuPipeline pipe_post;

    SageGpuTexture tex_sky_quarter;
    SageGpuTexture tex_noise_atlas;
    SageGpuTexture tex_cloud_map;
    SageGpuTexture tex_shadow;
    SageGpuTexture tex_shadow_near;
    SageGpuTexture tex_white;
    SageGpuTexture tex_flat_normal;
    SageGpuTexture tex_env_fallback;
    SageGpuTexture tex_env_hdr;
    SageGpuTexture tex_env_irr;
    SageGpuTexture tex_bsdf_lut;
    SageGpuTexture tex_sss_lut;
    /* M24 probe GI atlases + local reflection probe radiance. */
    SageGpuTexture tex_probe_sh;    /* RGBA16F: width = probe count, height = 12 (3 species x 4 L1 coeffs) */
    SageGpuTexture tex_probe_depth; /* RGBA16F: width = probe count, height = oct*oct (mean, mean^2) */
    SageGpuTexture tex_refl_rad;    /* RGBA16F mip chain captured from the reflection probe */
    SageGpuTexture tex_hdr_color;
    SageGpuTexture tex_hdr_depth;
    SageGpuTexture tex_hdr_depth_stored; /* Lazily allocated only on transmissive/SSSS frames */
    SageGpuTexture tex_trans_bg;         /* Lazily allocated W/2 x H/2 RGBA16F blurred background */
    SageGpuTexture tex_sss_ping;         /* Lazily allocated W x H RGBA16F ping target for SSSS H->V */
    SageGpuTexture tex_hdr_volumetric;   /* Lazily allocated W x H RGBA16F M20 fluid/volume composite */
    SageGpuTexture tex_out_rgba8; /* Only when use_swapchain == 0 */
    SageGpuTexture external_out_rgba8; /* Optional caller-supplied offscreen target */
    int32_t external_out_w;
    int32_t external_out_h;
    SageGpuSwapchain target_swapchain; /* Optional explicit swapchain handle */
    SageGpuSampler samp_linear;
    SageGpuSampler samp_repeat;
    SageGpuSampler samp_shadow;

    SageGpuBuffer ubo_frame;
    SageGpuBuffer ubo_frame_near;
    SageGpuBuffer ubo_materials;
    SageGpuBuffer ubo_sss_h;
    SageGpuBuffer ubo_sss_v;
    SageGpuBuffer ubo_sky;
    SageGpuBuffer ubo_batches[SAGE_R3D_MAX_BATCH_UBOS];
    uint32_t batch_cursor;
    SageGpuBuffer vb_debug;

    const SageSky* sky;
    int has_sky_pipelines;
    int has_env_irr;
    int has_bsdf_lut;
    int has_trans_pipelines;
    int has_sss_pipelines;
    SageSssTier sss_tier_req;
    SageMaterialDesc active_sss_desc;
    int has_active_sss_desc;
    uint32_t frame_counter;
    int32_t near_shadow_size;
    float env_intensity;
    float env_max_mip;
    float elapsed_seconds;
    /* M24 probe volume metadata (copied at upload so the CPU volume may be freed). */
    int has_probe_volume;
    int has_reflection_probe;
    uint32_t probe_count;
    uint32_t probe_dim[3];
    uint32_t probe_oct;
    float probe_origin[3];
    float probe_spacing[3];
    float probe_bake_sky_zenith[3];
    float probe_bake_sky_horizon[3];
    float probe_bake_sun_direction[3];
    float probe_bake_sun_color[3];
    float refl_intensity;
    float refl_box_min[3];
    float refl_box_max[3];
    float refl_capture[3];

    /* M16 material library & per-frame pooled 64-slot GPU material table */
    const SageMaterialLib* mat_lib;
    SageMaterialHandle frame_mat_handles[SAGE_R3D_MAX_FRAME_MATERIALS];
    SageMaterialGpu frame_mat_table[SAGE_R3D_MAX_FRAME_MATERIALS];
    uint32_t frame_mat_count;

    MeshSlot meshes[SAGE_R3D_MAX_MESHES];
    TexSlot textures[SAGE_R3D_MAX_TEXTURES];

    /* Per-frame scene state */
    SageCamera3D camera;
    SageSunLight3D sun;
    SagePostConfig3D post;
    float fog_extinction[3];
    float foliage_fade[2];
    float sky_zenith[3];
    float sky_horizon[3];
    float ground_color[3];
    SagePointLight3D point_lights[SAGE_R3D_MAX_POINT_LIGHTS];
    uint32_t point_light_count;

    SageMat4 view_proj;
    SageMat4 light_vp;
    SageMat4 light_vp_near;
    SageFrustum3D frustum;
    SageFrustum3D shadow_frustum_far;
    SageFrustum3D shadow_frustum_near;

    SubmittedItem* items;
    uint32_t item_count;

    /* Per-frame instance record scratch for instanced draw groups. */
    SageR3DInstanceGpu* inst_scratch;
    uint32_t inst_scratch_used;
    uint32_t inst_scratch_cap;

    SageR3DDebugVert* debug_verts;
    uint32_t debug_vert_count;

    SageRender3DOverlayFn overlay_fn;
    void* overlay_ud;

    /* M20: depth-aware liquid / volume composite written after scene resolve. */
    SageR3DVolumetricFn volumetric_fn;
    void* volumetric_ud;

    /* M21 quality profiles & dynamic resolution. Targets only grow; smaller
     * tiers render into a sub-rectangle of the allocated size. */
    SageR3dQualityProfile q_requested;
    SageR3dQualityProfile q_active;
    int q_pending;
    SageR3dDynRes dynres;
    int32_t render_w;
    int32_t render_h;
    int prepass_on;
    int32_t shadow_far_alloc;
    int32_t shadow_near_alloc;
    /* M22 temporal state */
    SageGpuShader sh_taa_fs, sh_vel_vs, sh_vel_fs;
    SageGpuRenderPass rp_taa, rp_velocity;
    SageGpuPipeline pipe_taa, pipe_velocity;
    SageGpuBuffer ubo_taa, ubo_velocity;
    int has_taa_pipelines, has_velocity_pipelines;
    SageGpuTexture tex_taa_hist[2]; /* Output-res RGBA16F ping-pong; [taa_hist_idx] is the newest */
    SageGpuTexture tex_motion;      /* RGBA16F per-object motion */
    int taa_hist_idx;
    int taa_history_valid;
    int taa_reset_req;
    int taa_was_on;
    int taa_on_frame;
    uint32_t taa_frame;
    uint32_t taa_resets;
    SageMat4 prev_view_proj;
    int has_prev_view_proj;
    SageCamera3D prev_camera;
    SageMat4 frame_prev_view_proj;   /* The previous-frame matrices the last frame used */
    SageCamera3D frame_prev_camera;
    float jitter_px[2];
    float jitter_uv[2];
    int subpix_enabled;
    float subpix_px[2];
    /* M23 cinematic post: DoF gather and motion-blur reconstruction */
    SageGpuShader sh_dof_fs, sh_mblur_fs;
    SageGpuRenderPass rp_dof, rp_mblur;
    SageGpuPipeline pipe_dof, pipe_mblur;
    SageGpuBuffer ubo_dof, ubo_mblur;
    int has_dof_pipelines, has_mblur_pipelines;
    SageGpuTexture tex_dof;   /* RGBA16F gather target (content at the tier sub-rect) */
    SageGpuTexture tex_mblur; /* RGBA16F reconstruction target (output resolution) */
    int dof_on_frame, mb_on_frame;
    float focus_distance_m; /* resolved focus distance for this frame */
    int32_t frame_seed;     /* >= 0 overrides temporal jitter/dither indices (offline shots) */
    int cine_reset_frame;   /* 1 = camera cut / history reset: no reprojection motion this frame */
    uint32_t sky_alloc_tier;   /* SageR3dResTier of tex_sky_quarter */
    uint32_t trans_alloc_tier; /* SageR3dResTier of tex_trans_bg */
    int32_t sky_alloc_w, sky_alloc_h;
    int32_t trans_alloc_w, trans_alloc_h;

    /* M25 projected decals: per-frame submissions, CPU cluster binning into an
     * RGBA32F data texture and a three-page RGBA8 atlas (albedo, normal, ORM). */
    SageR3dDecal* decals;
    uint32_t decal_count;
    uint32_t submit_layers;
    float* decal_data;              /* CPU copy of the data texture (RGBA32F) */
    float* decal_data_prev;         /* Last uploaded contents (skip unchanged uploads) */
    uint32_t decal_data_rows;       /* Rows allocated in decal_data / tex_decal_data */
    uint32_t decal_data_prev_texels;
    uint32_t* decal_scratch;        /* Sorting + per-cluster counters */
    int32_t* decal_ranges;          /* Per visible decal cluster range (x0,x1,y0,y1,z0,z1) */
    SageGpuTexture tex_decal_data;
    SageGpuTexture tex_decal_atlas;
    uint8_t* decal_atlas;           /* CPU mip 0: PAGE x 3*PAGE RGBA8 */
    int decal_atlas_dirty;
    uint32_t decal_image_count;
    float decal_image_rect[SAGE_R3D_MAX_DECAL_IMAGES][4]; /* u0, v0, du, dv inside the albedo page */
    uint8_t decal_image_pages[SAGE_R3D_MAX_DECAL_IMAGES]; /* bit 0 = normal page, bit 1 = ORM page */
    uint32_t atlas_shelf_x, atlas_shelf_y, atlas_shelf_h;

    SageRender3DStats stats;
};

/* =========================================================================
 * Defaults
 * =========================================================================*/
SageRender3DConfig sage_r3d_config_default(void) {
    SageRender3DConfig c;
    memset(&c, 0, sizeof(c));
    c.width = 960;
    c.height = 540;
    c.shadow_map_size = 1024;
    c.use_swapchain = 1;
    c.enable_shadows = 1;
    c.enable_hdr_post = 1;
    c.enable_depth_prepass = -1; /* Auto: TBDR HSR/FPK single-pass on Apple/Mali, depth pre-pass on IMR */
    return c;
}

SageCamera3D sage_r3d_camera_default(void) {
    SageCamera3D c;
    memset(&c, 0, sizeof(c));
    c.position[0] = 0.0f; c.position[1] = 8.0f; c.position[2] = 14.0f;
    c.target[0] = 0.0f;   c.target[1] = 0.5f;   c.target[2] = 0.0f;
    c.up[0] = 0.0f;       c.up[1] = 1.0f;       c.up[2] = 0.0f;
    c.fov_y_degrees = 50.0f;
    c.near_plane = 0.15f;
    c.far_plane = 120.0f;
    return c;
}

SageMaterial3D sage_r3d_material_default(void) {
    SageMaterial3D m;
    memset(&m, 0, sizeof(m));
    m.base_color[0] = 0.78f; m.base_color[1] = 0.78f; m.base_color[2] = 0.76f; m.base_color[3] = 1.0f;
    m.metallic = 0.0f;
    m.roughness = 0.55f;
    m.emissive = 0.0f;
    m.ao = 1.0f;
    m.albedo_tex = SAGE_R3D_INVALID_TEXTURE;
    m.orm_tex = SAGE_R3D_INVALID_TEXTURE;
    m.normal_tex = SAGE_R3D_INVALID_TEXTURE;
    m.alpha_cutoff = 0.0f;
    return m;
}

SageMaterial3D sage_r3d_material_from_desc(const SageMaterialDesc* in_desc) {
    SageMaterialDesc d;
    SageMaterial3D out = sage_r3d_material_default();
    float base_luma, emis_luma;
    if (!in_desc) return out;
    d = *in_desc;
    sage_material_sanitize(&d);

    out.base_color[0] = d.base_color[0] * d.base_weight;
    out.base_color[1] = d.base_color[1] * d.base_weight;
    out.base_color[2] = d.base_color[2] * d.base_weight;
    /* Approximate transmission as reduced alpha in the legacy M4 pipeline until M16 BTDF pass. */
    out.base_color[3] = d.opacity * (1.0f - 0.72f * (1.0f - d.metallic) * d.transmission);
    out.metallic = d.metallic;
    out.roughness = d.roughness < 0.04f ? 0.04f : d.roughness;
    /* Scalar emissive fallback mapped onto base_color when base_color is dark or distinct. */
    emis_luma = (0.2126f * d.emissive_color[0] + 0.7152f * d.emissive_color[1] + 0.0722f * d.emissive_color[2]) * d.emissive_strength;
    base_luma = 0.2126f * out.base_color[0] + 0.7152f * out.base_color[1] + 0.0722f * out.base_color[2];
    if (emis_luma > 1e-4f) {
        if (base_luma < 0.05f) {
            out.base_color[0] = d.emissive_color[0];
            out.base_color[1] = d.emissive_color[1];
            out.base_color[2] = d.emissive_color[2];
            out.emissive = d.emissive_strength;
        } else {
            out.emissive = emis_luma / base_luma;
        }
    }
    out.ao = d.ao;
    out.albedo_tex = (SageTexture3D)d.albedo_tex;
    out.orm_tex = (SageTexture3D)d.orm_tex;
    out.normal_tex = (SageTexture3D)d.normal_tex;
    out.alpha_cutoff = ((d.shading_flags & SAGE_MAT_FLAG_ALPHA_CUTOUT) != 0u || d.alpha_cutoff > 0.01f)
                           ? d.alpha_cutoff
                           : 0.0f;
    return out;
}

SageMaterialDesc sage_r3d_material_to_desc(const SageMaterial3D* mat, const char* name) {
    SageMaterialDesc d = sage_material_desc_default();
    if (name && name[0] != '\0') {
        size_t i = 0u;
        while (i + 1u < SAGE_MATERIAL_NAME_CAPACITY && name[i] != '\0') {
            d.name[i] = name[i];
            ++i;
        }
        d.name[i] = '\0';
    }
    if (!mat) return d;
    d.base_color[0] = mat->base_color[0];
    d.base_color[1] = mat->base_color[1];
    d.base_color[2] = mat->base_color[2];
    d.opacity = mat->base_color[3];
    d.metallic = mat->metallic;
    d.roughness = mat->roughness;
    if (mat->emissive > 1e-4f) {
        d.emissive_color[0] = mat->base_color[0];
        d.emissive_color[1] = mat->base_color[1];
        d.emissive_color[2] = mat->base_color[2];
        d.emissive_strength = mat->emissive;
    }
    d.ao = mat->ao;
    d.albedo_tex = (SageMaterialTexId)mat->albedo_tex;
    d.orm_tex = (SageMaterialTexId)mat->orm_tex;
    d.normal_tex = (SageMaterialTexId)mat->normal_tex;
    d.alpha_cutoff = mat->alpha_cutoff;
    if (mat->alpha_cutoff > 0.01f) {
        d.shading_flags |= SAGE_MAT_FLAG_ALPHA_CUTOUT;
    }
    sage_material_sanitize(&d);
    return d;
}

SageSunLight3D sage_r3d_sun_default(void) {
    SageSunLight3D s;
    s.direction[0] = -0.45f; s.direction[1] = -0.82f; s.direction[2] = -0.35f;
    s.color[0] = 1.0f; s.color[1] = 0.96f; s.color[2] = 0.88f;
    s.intensity = 2.8f;
    s.shadow_extent = 16.0f;
    s.shadow_bias = 0.0025f;
    s.cast_shadows = 1;
    return s;
}

SagePostConfig3D sage_r3d_post_default(void) {
    SagePostConfig3D p;
    memset(&p, 0, sizeof(p)); /* M23 lens fields (grain / CA / letterbox) default off, never stack garbage */
    p.tonemap = SAGE_TONEMAP_ACES;
    p.exposure = 1.05f;
    p.bloom_threshold = 1.15f;
    p.bloom_strength = 0.25f;
    p.saturation = 1.06f;
    p.vignette = 0.16f;
    p.stylized_grade = 0.0f;
    return p;
}

/* =========================================================================
 * Render Target Management (Mali-G610 Transient Depth + Pooled HDR Targets)
 * =========================================================================*/
static void destroy_size_targets(SageRender3D* r3d) {
    if (!r3d || !r3d->gpu) return;
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_sky_quarter);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_hdr_color);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_hdr_depth);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_hdr_depth_stored);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_trans_bg);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_sss_ping);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_hdr_volumetric);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_out_rgba8);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_taa_hist[0]);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_taa_hist[1]);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_motion);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_dof);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_mblur);
    r3d->tex_taa_hist[0] = 0u;
    r3d->tex_taa_hist[1] = 0u;
    r3d->tex_motion = 0u;
    r3d->tex_dof = 0u;
    r3d->tex_mblur = 0u;
    r3d->taa_history_valid = 0;
    r3d->tex_sky_quarter = 0u;
    r3d->tex_hdr_color = 0u;
    r3d->tex_hdr_depth = 0u;
    r3d->tex_hdr_depth_stored = 0u;
    r3d->tex_trans_bg = 0u;
    r3d->tex_sss_ping = 0u;
    r3d->tex_hdr_volumetric = 0u;
    r3d->tex_out_rgba8 = 0u;
}

static SageResult ensure_sss_targets(SageRender3D* r3d) {
    SageGpuTextureDesc td;
    int32_t w, h;
    if (!r3d || r3d->is_ink) return SAGE_OK;
    if (r3d->tex_hdr_depth_stored != SAGE_GPU_INVALID_HANDLE &&
        r3d->tex_sss_ping != SAGE_GPU_INVALID_HANDLE) {
        return SAGE_OK;
    }
    w = r3d->cfg.width > 0 ? r3d->cfg.width : 960;
    h = r3d->cfg.height > 0 ? r3d->cfg.height : 540;
    memset(&td, 0, sizeof(td));
    td.width = (uint32_t)w;
    td.height = (uint32_t)h;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_hdr_depth_stored == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_depth_stored) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_sss_ping == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_sss_ping) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

static int32_t r3d_tier_dim(int32_t full, uint32_t tier) {
    int32_t v;
    if (full < 1) full = 1;
    switch (tier) {
    case SAGE_R3D_RES_QUARTER: v = full / 4; break;
    case SAGE_R3D_RES_FULL: v = full; break;
    case SAGE_R3D_RES_HALF:
    default: v = full / 2; break;
    }
    return v > 1 ? v : 1;
}

static SageResult ensure_trans_targets(SageRender3D* r3d) {
    SageGpuTextureDesc td;
    int32_t w, h;
    if (!r3d || r3d->is_ink) return SAGE_OK;
    if (r3d->tex_hdr_depth_stored != SAGE_GPU_INVALID_HANDLE &&
        r3d->tex_trans_bg != SAGE_GPU_INVALID_HANDLE) {
        return SAGE_OK;
    }
    w = r3d->cfg.width > 0 ? r3d->cfg.width : 960;
    h = r3d->cfg.height > 0 ? r3d->cfg.height : 540;
    memset(&td, 0, sizeof(td));
    td.width = (uint32_t)w;
    td.height = (uint32_t)h;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_hdr_depth_stored == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_depth_stored) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (r3d->trans_alloc_tier == SAGE_R3D_RES_OFF) r3d->trans_alloc_tier = SAGE_R3D_RES_HALF;
    r3d->trans_alloc_w = r3d_tier_dim(w, r3d->trans_alloc_tier);
    r3d->trans_alloc_h = r3d_tier_dim(h, r3d->trans_alloc_tier);
    td.width = (uint32_t)r3d->trans_alloc_w;
    td.height = (uint32_t)r3d->trans_alloc_h;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_trans_bg == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_trans_bg) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

/* M22: stored depth, output-res history ping-pong and (optionally) the per-object motion target. */
static SageResult ensure_taa_targets(SageRender3D* r3d, int per_object) {
    SageGpuTextureDesc td;
    int32_t w, h;
    int k;
    if (!r3d || r3d->is_ink) return SAGE_ERR_UNSUPPORTED;
    w = r3d->cfg.width > 0 ? r3d->cfg.width : 960;
    h = r3d->cfg.height > 0 ? r3d->cfg.height : 540;
    memset(&td, 0, sizeof(td));
    td.width = (uint32_t)w;
    td.height = (uint32_t)h;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_hdr_depth_stored == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_depth_stored) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    for (k = 0; k < 2; ++k) {
        if (r3d->tex_taa_hist[k] == SAGE_GPU_INVALID_HANDLE) {
            if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_taa_hist[k]) != SAGE_OK) return SAGE_ERR_RENDER;
            r3d->taa_history_valid = 0;
        }
    }
    if (per_object && r3d->tex_motion == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_motion) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

/* M23: DoF gather and motion-blur reconstruction targets, output-resolution
 * RGBA16F (DoF content occupies a tier-sized top-left sub-rect). Both need the
 * stored scene depth the temporal path also uses. */
static SageResult ensure_cine_targets(SageRender3D* r3d, int need_dof, int need_mb) {
    SageGpuTextureDesc td;
    int32_t w, h;
    if (!r3d || r3d->is_ink) return SAGE_ERR_UNSUPPORTED;
    if (!need_dof && !need_mb) return SAGE_OK;
    w = r3d->cfg.width > 0 ? r3d->cfg.width : 960;
    h = r3d->cfg.height > 0 ? r3d->cfg.height : 540;
    memset(&td, 0, sizeof(td));
    td.width = (uint32_t)w;
    td.height = (uint32_t)h;
    td.mip_levels = 1u;
    if (need_dof || need_mb) {
        td.format = SAGE_GPU_FORMAT_D32_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
        if (r3d->tex_hdr_depth_stored == SAGE_GPU_INVALID_HANDLE &&
            sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_depth_stored) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
    }
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (need_dof && r3d->tex_dof == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_dof) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (need_mb && r3d->tex_mblur == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_mblur) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

static SageResult ensure_volumetric_targets(SageRender3D* r3d) {
    SageGpuTextureDesc td;
    int32_t w, h;
    if (!r3d || r3d->is_ink) return SAGE_ERR_UNSUPPORTED;
    if (r3d->tex_hdr_depth_stored != SAGE_GPU_INVALID_HANDLE &&
        r3d->tex_hdr_volumetric != SAGE_GPU_INVALID_HANDLE) {
        return SAGE_OK;
    }
    w = r3d->cfg.width > 0 ? r3d->cfg.width : 960;
    h = r3d->cfg.height > 0 ? r3d->cfg.height : 540;
    memset(&td, 0, sizeof(td));
    td.width = (uint32_t)w;
    td.height = (uint32_t)h;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_hdr_depth_stored == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_depth_stored) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (r3d->tex_hdr_volumetric == SAGE_GPU_INVALID_HANDLE &&
        sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_volumetric) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

static SageResult create_size_targets(SageRender3D* r3d, int32_t w, int32_t h) {
    SageGpuTextureDesc td;
    if (w <= 0) w = 960;
    if (h <= 0) h = 540;
    r3d->cfg.width = w;
    r3d->cfg.height = h;
    /* tex_trans_bg is lazily (re)created at this tier; track its size up front so
     * uv scales are right on the frame it first appears. */
    if (r3d->trans_alloc_tier == SAGE_R3D_RES_OFF) r3d->trans_alloc_tier = SAGE_R3D_RES_HALF;
    r3d->trans_alloc_w = r3d_tier_dim(w, r3d->trans_alloc_tier);
    r3d->trans_alloc_h = r3d_tier_dim(h, r3d->trans_alloc_tier);

    destroy_size_targets(r3d);
    if (r3d->is_ink) {
        if (!r3d->cfg.use_swapchain) {
            memset(&td, 0, sizeof(td));
            td.width = (uint32_t)w; td.height = (uint32_t)h; td.mip_levels = 1u;
            td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
            td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_SRC;
            return sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_out_rgba8);
        }
        return SAGE_OK;
    }

    memset(&td, 0, sizeof(td));
    if (r3d->sky_alloc_tier == SAGE_R3D_RES_OFF) r3d->sky_alloc_tier = SAGE_R3D_RES_HALF;
    r3d->sky_alloc_w = r3d_tier_dim(w, r3d->sky_alloc_tier);
    r3d->sky_alloc_h = r3d_tier_dim(h, r3d->sky_alloc_tier);
    td.width = (uint32_t)r3d->sky_alloc_w;
    td.height = (uint32_t)r3d->sky_alloc_h;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_sky_quarter) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    td.width = (uint32_t)w;
    td.height = (uint32_t)h;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_color) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    /* Strictly tile-local TRANSIENT depth on TBDR GPUs (Apple Silicon MoltenVK & Arm Mali-G610 panvk)! */
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSIENT;
    if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_hdr_depth) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    if (!r3d->cfg.use_swapchain) {
        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_SRC;
        if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_out_rgba8) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
    }
    return SAGE_OK;
}

static float ink_aces_channel(float x) {
    float a = x * (x + 0.0245786f) - 0.000090537f;
    float b = x * (0.983729f * x + 0.4329510f) + 0.238081f;
    float v = (b > 1e-6f) ? (a / b) : 0.0f;
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static void ink_aces_filmic_srgb(const float hdr[3], float exposure, float out_rgb[3]) {
    float r = hdr[0] * exposure;
    float g = hdr[1] * exposure;
    float b = hdr[2] * exposure;
    /* Stephen Hill AP1 ACES input matrix */
    float ar = 0.59719f * r + 0.35458f * g + 0.04823f * b;
    float ag = 0.07600f * r + 0.90834f * g + 0.01566f * b;
    float ab = 0.02840f * r + 0.13383f * g + 0.83777f * b;
    ar = ink_aces_channel(ar);
    ag = ink_aces_channel(ag);
    ab = ink_aces_channel(ab);
    /* AP1 -> sRGB output matrix */
    r =  1.60475f * ar - 0.53108f * ag - 0.07367f * ab;
    g = -0.10208f * ar + 1.10813f * ag - 0.00605f * ab;
    b = -0.00327f * ar - 0.07276f * ag + 1.07602f * ab;
    r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
    g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
    b = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
    out_rgb[0] = powf(r, 1.0f / 2.2f);
    out_rgb[1] = powf(g, 1.0f / 2.2f);
    out_rgb[2] = powf(b, 1.0f / 2.2f);
}

static void ink_fallback_sky_fragment(float out_rgba[4],
                                      float frag_x,
                                      float frag_y,
                                      float res_x,
                                      float res_y,
                                      const void* push_data,
                                      uint32_t push_size,
                                      const void* ud) {
    const SageRender3D* r3d = (const SageRender3D*)ud;
    float ny = frag_y / (res_y > 1.0f ? res_y : 1.0f);
    float bg_rgb[3];
    (void)push_data; (void)push_size;
    if (!r3d) {
        out_rgba[0] = 0.7f; out_rgba[1] = 0.78f; out_rgba[2] = 0.85f; out_rgba[3] = 1.0f;
        return;
    }
    {
        const SageWeatherState* ws = r3d->sky ? sage_sky_state(r3d->sky) : NULL;
        const float* zen = ws ? ws->sky_zenith : r3d->sky_zenith;
        const float* hor = ws ? ws->sky_horizon : r3d->sky_horizon;
        const float* gnd = ws ? ws->ground_albedo : r3d->ground_color;
        float flash = ws ? ws->lightning_flash : 0.0f;
        float r, g, b;
        if (ny >= 0.45f) {
            float t = (ny - 0.45f) / 0.55f;
            r = hor[0] + (zen[0] - hor[0]) * t;
            g = hor[1] + (zen[1] - hor[1]) * t;
            b = hor[2] + (zen[2] - hor[2]) * t;
            if (ws && ws->cloud_coverage > 0.1f) {
                float band = expf(-fabsf(t - 0.35f) * 9.0f) * ws->cloud_coverage * 0.42f;
                float c_luma = ws->is_night ? 0.18f : (0.85f - 0.45f * ws->storm_intensity);
                r += (c_luma - r) * band;
                g += (c_luma - g) * band;
                b += (c_luma - b) * band;
            }
        } else {
            float t = ny / 0.45f;
            r = gnd[0] * (0.75f + 0.25f * t);
            g = gnd[1] * (0.75f + 0.25f * t);
            b = gnd[2] * (0.75f + 0.25f * t);
        }
        if (flash > 0.01f) {
            r += ws->lightning_color[0] * flash * 0.65f;
            g += ws->lightning_color[1] * flash * 0.65f;
            b += ws->lightning_color[2] * flash * 0.65f;
        }
        bg_rgb[0] = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
        bg_rgb[1] = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
        bg_rgb[2] = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
    }

    /* M16 Grade 1 Ink parity: evaluate CPU sage_bsdf_eval() for submitted material items */
    if (r3d->mat_lib && r3d->item_count > 0u) {
        float fwd[3], right[3], up[3], rd[3];
        float aspect = (res_y > 1.0f) ? (res_x / res_y) : (16.0f / 9.0f);
        float tan_hf = tanf(0.5f * sage_camera_fov_y_deg(&r3d->camera) * (SAGE_R3D_PI / 180.0f));
        float ndc_x = (frag_x / (res_x > 1.0f ? res_x : 1.0f)) * 2.0f - 1.0f;
        float ndc_y = ny * 2.0f - 1.0f;
        float best_t = 1e30f;
        int best_idx = -1;
        uint32_t i;

        v3_sub(r3d->camera.target, r3d->camera.position, fwd);
        v3_norm(fwd);
        v3_cross(fwd, r3d->camera.up, right);
        v3_norm(right);
        v3_cross(right, fwd, up);
        v3_norm(up);

        rd[0] = fwd[0] + right[0] * (ndc_x * aspect * tan_hf) + up[0] * (ndc_y * tan_hf);
        rd[1] = fwd[1] + right[1] * (ndc_x * aspect * tan_hf) + up[1] * (ndc_y * tan_hf);
        rd[2] = fwd[2] + right[2] * (ndc_x * aspect * tan_hf) + up[2] * (ndc_y * tan_hf);
        v3_norm(rd);

        for (i = 0u; i < r3d->item_count; ++i) {
            const SubmittedItem* it = &r3d->items[i];
            float oc[3], b_val, c_val, disc, t_hit;
            if (!it->visible_camera || it->mat_handle == SAGE_MATERIAL_INVALID_HANDLE) continue;
            if (it->world_radius <= 1e-4f) continue;
            v3_sub(r3d->camera.position, it->world_center, oc);
            b_val = v3_dot(oc, rd);
            c_val = v3_dot(oc, oc) - it->world_radius * it->world_radius;
            disc = b_val * b_val - c_val;
            if (disc < 0.0f) continue;
            t_hit = -b_val - sqrtf(disc);
            if (t_hit > 0.01f && t_hit < best_t) {
                best_t = t_hit;
                best_idx = (int)i;
            }
        }

        if (best_idx >= 0) {
            const SubmittedItem* it = &r3d->items[best_idx];
            const SageMaterialDesc* md = sage_material_lib_get(r3d->mat_lib, it->mat_handle);
            if (md) {
                float hit[3], n_w[3], wo_w[3], wi_w[3];
                float wo_l[3], wi_l[3], f_sun[3] = {0.0f, 0.0f, 0.0f};
                float hdr[3] = {0.0f, 0.0f, 0.0f};
                SageBsdfFrame frame;
                float ndl, hemi_t, amb_r, amb_g, amb_b;

                hit[0] = r3d->camera.position[0] + rd[0] * best_t;
                hit[1] = r3d->camera.position[1] + rd[1] * best_t;
                hit[2] = r3d->camera.position[2] + rd[2] * best_t;
                v3_sub(hit, it->world_center, n_w);
                v3_norm(n_w);
                wo_w[0] = -rd[0]; wo_w[1] = -rd[1]; wo_w[2] = -rd[2];
                wi_w[0] = -r3d->sun.direction[0];
                wi_w[1] = -r3d->sun.direction[1];
                wi_w[2] = -r3d->sun.direction[2];
                v3_norm(wi_w);

                sage_bsdf_frame_from_normal(n_w, &frame);
                sage_bsdf_frame_to_local(&frame, wo_w, wo_l);
                sage_bsdf_frame_to_local(&frame, wi_w, wi_l);

                ndl = wi_l[2] > 0.0f ? wi_l[2] : 0.0f;
                if (ndl > 0.0f && wo_l[2] > 0.0f) {
                    sage_bsdf_eval(md, wo_l, wi_l, SAGE_BSDF_TRANSPORT_RADIANCE, f_sun);
                    hdr[0] += f_sun[0] * r3d->sun.color[0] * r3d->sun.intensity * ndl;
                    hdr[1] += f_sun[1] * r3d->sun.color[1] * r3d->sun.intensity * ndl;
                    hdr[2] += f_sun[2] * r3d->sun.color[2] * r3d->sun.intensity * ndl;
                }
                if (md->subsurface_weight > 0.01f && wo_l[2] > 0.0f) {
                    float f_sss[3] = {0.0f, 0.0f, 0.0f};
                    sage_bssrdf_eval_thin_translucency(md, wo_l, wi_l, 0.018f, f_sss);
                    hdr[0] += f_sss[0] * r3d->sun.color[0] * r3d->sun.intensity;
                    hdr[1] += f_sss[1] * r3d->sun.color[1] * r3d->sun.intensity;
                    hdr[2] += f_sss[2] * r3d->sun.color[2] * r3d->sun.intensity;
                }

                /* Hemisphere ambient approximation matching PBR shader fallback */
                hemi_t = 0.5f * n_w[1] + 0.5f;
                amb_r = r3d->ground_color[0] + (r3d->sky_horizon[0] - r3d->ground_color[0]) * hemi_t;
                amb_g = r3d->ground_color[1] + (r3d->sky_horizon[1] - r3d->ground_color[1]) * hemi_t;
                amb_b = r3d->ground_color[2] + (r3d->sky_horizon[2] - r3d->ground_color[2]) * hemi_t;
                {
                    float kd = (1.0f - md->metallic) * (1.0f - md->transmission);
                    float f0_d = sage_bsdf_ior_to_f0(md->ior, md->specular_ior_level);
                    float f_env[3];
                    float f0_rgb[3];
                    f0_rgb[0] = f0_d + (md->base_color[0] - f0_d) * md->metallic;
                    f0_rgb[1] = f0_d + (md->base_color[1] - f0_d) * md->metallic;
                    f0_rgb[2] = f0_d + (md->base_color[2] - f0_d) * md->metallic;
                    sage_fresnel_schlick(wo_l[2] > 0.0f ? wo_l[2] : 0.0f, f0_rgb, f_env);
                    hdr[0] += (md->base_color[0] * kd + f_env[0]) * amb_r * 0.45f * md->ao;
                    hdr[1] += (md->base_color[1] * kd + f_env[1]) * amb_g * 0.45f * md->ao;
                    hdr[2] += (md->base_color[2] * kd + f_env[2]) * amb_b * 0.45f * md->ao;
                    if (md->transmission > 0.01f) {
                        float atten[3] = {1.0f, 1.0f, 1.0f};
                        if (!(md->shading_flags & SAGE_MAT_FLAG_THIN_WALLED)) {
                            sage_bsdf_beer_lambert(md->attenuation_color, md->attenuation_distance_m,
                                                   it->world_radius * 2.0f, atten);
                        }
                        hdr[0] += bg_rgb[0] * md->base_color[0] * atten[0] * md->transmission * (1.0f - f_env[0]);
                        hdr[1] += bg_rgb[1] * md->base_color[1] * atten[1] * md->transmission * (1.0f - f_env[1]);
                        hdr[2] += bg_rgb[2] * md->base_color[2] * atten[2] * md->transmission * (1.0f - f_env[2]);
                    }
                }
                hdr[0] += md->emissive_color[0] * md->emissive_strength;
                hdr[1] += md->emissive_color[1] * md->emissive_strength;
                hdr[2] += md->emissive_color[2] * md->emissive_strength;

                ink_aces_filmic_srgb(hdr, r3d->post.exposure > 0.0f ? r3d->post.exposure : 1.05f, out_rgba);
                out_rgba[3] = 1.0f;
                return;
            }
        }
    }

    out_rgba[0] = bg_rgb[0];
    out_rgba[1] = bg_rgb[1];
    out_rgba[2] = bg_rgb[2];
    out_rgba[3] = 1.0f;
}

static int r3d_str_contains_ci(const char* hay, const char* needle) {
    size_t i, j, nlen;
    if (!hay || !needle) return 0;
    nlen = strlen(needle);
    if (nlen == 0u) return 1;
    for (i = 0u; hay[i] != '\0'; ++i) {
        for (j = 0u; j < nlen && hay[i + j] != '\0'; ++j) {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

static int r3d_is_tbdr_hsr_gpu(const char* name) {
    return r3d_str_contains_ci(name, "apple") ||
           r3d_str_contains_ci(name, "mali") ||
           r3d_str_contains_ci(name, "immortalis") ||
           r3d_str_contains_ci(name, "powervr") ||
           r3d_str_contains_ci(name, "adreno");
}

/* M21: CUSTOM profile reproducing SageRender3DConfig exactly (pre-M21 output). */
static void r3d_profile_from_config(const SageRender3D* r3d, SageR3dQualityProfile* out) {
    SageR3dQualityProfile p;
    int32_t far_size = r3d->cfg.shadow_map_size > 0 ? r3d->cfg.shadow_map_size : 1024;
    (void)sage_r3d_quality_preset(SAGE_R3D_QUALITY_AUTHORING, &p);
    p.preset = (uint32_t)SAGE_R3D_QUALITY_CUSTOM;
    memset(p.name, 0, sizeof(p.name));
    memcpy(p.name, "config", 6u);
    p.shadow_cascades = r3d->cfg.enable_shadows ? 2u : 0u;
    p.shadow_far_size = (uint32_t)far_size;
    p.shadow_near_size = (uint32_t)(far_size > 1024 ? 1024 : far_size);
    p.shadow_pcf_radius = 1u;
    p.sss_tier = SAGE_SSS_TIER_AUTO;
    p.transmission = SAGE_R3D_RES_HALF;
    p.clouds = SAGE_R3D_RES_HALF;
    p.bloom = r3d->cfg.enable_hdr_post ? 1u : 0u;
    p.depth_prepass = r3d->cfg.enable_depth_prepass ? 1 : 0;
    p.render_scale = 1.0f;
    p.dynamic_resolution = 0u;
    p.vram_budget_bytes = 0u;
    (void)sage_r3d_quality_validate(&p, out, NULL);
}

SageRender3D* sage_r3d_create(SageGpuDevice* gpu,
                              const SageRender3DConfig* config,
                              const SageRender3DShaders* shaders,
                              const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageRender3D* r3d;
    SageGpuBufferDesc bd;
    SageGpuSamplerDesc sd;
    SageGpuRenderPassDesc rpd;
    SageGpuGraphicsPipelineDesc pd;

    if (!gpu) return NULL;
    r3d = (SageRender3D*)sage_alloc(&alloc, sizeof(*r3d));
    if (!r3d) return NULL;
    memset(r3d, 0, sizeof(*r3d));
    r3d->allocator = alloc;
    r3d->frame_seed = -1;
    r3d->submit_layers = SAGE_R3D_LAYER_WORLD;
    r3d->gpu = gpu;
    r3d->cfg = config ? *config : sage_r3d_config_default();
    if (r3d->cfg.shadow_map_size <= 0) r3d->cfg.shadow_map_size = 1024;
    sage_gpu_device_info(gpu, &r3d->gpu_info);
    r3d->is_vulkan = (r3d->gpu_info.backend == SAGE_GPU_BACKEND_VULKAN);
    r3d->is_ink = (r3d->gpu_info.backend == SAGE_GPU_BACKEND_INK);
    if (r3d->cfg.enable_depth_prepass < 0) {
        /* TBDR GPUs (Apple HSR / Mali FPK) reject occluded opaque pixels in silicon in 1 pass once
         * discard is removed from opaque shaders; IMR desktop GPUs benefit from explicit pre-pass. */
        r3d->cfg.enable_depth_prepass = r3d_is_tbdr_hsr_gpu(r3d->gpu_info.device_name) ? 0 : 1;
    }
    r3d_profile_from_config(r3d, &r3d->q_active);
    r3d->q_requested = r3d->q_active;
    sage_r3d_dynres_reset(&r3d->dynres, &r3d->q_active);
    r3d->sky_alloc_tier = SAGE_R3D_RES_HALF;
    r3d->trans_alloc_tier = SAGE_R3D_RES_HALF;
    r3d->render_w = r3d->cfg.width;
    r3d->render_h = r3d->cfg.height;
    r3d->prepass_on = r3d->cfg.enable_depth_prepass ? 1 : 0;

    /* Bright muted daylight sky defaults (great contrast!) */
    r3d->sky_zenith[0]  = 0.44f; r3d->sky_zenith[1]  = 0.62f; r3d->sky_zenith[2]  = 0.80f;
    r3d->sky_horizon[0] = 0.84f; r3d->sky_horizon[1] = 0.88f; r3d->sky_horizon[2] = 0.86f;
    r3d->ground_color[0]= 0.56f; r3d->ground_color[1]= 0.58f; r3d->ground_color[2]= 0.54f;

    r3d->items = (SubmittedItem*)sage_alloc(&alloc, SAGE_R3D_MAX_SUBMITTED * sizeof(SubmittedItem));
    r3d->debug_verts = (SageR3DDebugVert*)sage_alloc(&alloc, (size_t)SAGE_R3D_MAX_DEBUG_LINES * 2u * sizeof(SageR3DDebugVert));
    if (!r3d->items || !r3d->debug_verts) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    if (create_size_targets(r3d, r3d->cfg.width, r3d->cfg.height) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    if (r3d->is_ink) {
        /* Set up minimal Ink fallback pass so offscreen readback works cleanly. */
        SageGpuShaderDesc sv = {0}, sf = {0};
        sv.stage = SAGE_GPU_STAGE_VERTEX;
        sf.stage = SAGE_GPU_STAGE_FRAGMENT;
        sf.ink_fragment_fn = ink_fallback_sky_fragment;
        sf.ink_user_data = r3d;
        memset(&rpd, 0, sizeof(rpd));
        rpd.color_attachment_count = 1u;
        rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
        rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
        rpd.color_attachments[0].is_swapchain = r3d->cfg.use_swapchain;
        if (sage_gpu_shader_create(gpu, &sv, &r3d->sh_post_vs) == SAGE_OK &&
            sage_gpu_shader_create(gpu, &sf, &r3d->sh_post_fs) == SAGE_OK &&
            sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_post) == SAGE_OK) {
            memset(&pd, 0, sizeof(pd));
            pd.vertex_shader = r3d->sh_post_vs;
            pd.fragment_shader = r3d->sh_post_fs;
            pd.render_pass = r3d->rp_post;
            pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
            (void)sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_post);
        }
        return r3d;
    }

    if (!shaders) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Shadow map D32_FLOAT textures (far cascade + crisp near cascade) */
    {
        SageGpuTextureDesc td;
        memset(&td, 0, sizeof(td));
        td.width = (uint32_t)r3d->cfg.shadow_map_size;
        td.height = (uint32_t)r3d->cfg.shadow_map_size;
        td.mip_levels = 1u;
        td.format = SAGE_GPU_FORMAT_D32_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
        if (sage_gpu_texture_create(gpu, &td, &r3d->tex_shadow) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        r3d->near_shadow_size = r3d->cfg.shadow_map_size > 1024 ? 1024 : r3d->cfg.shadow_map_size;
        td.width = (uint32_t)r3d->near_shadow_size;
        td.height = (uint32_t)r3d->near_shadow_size;
        if (sage_gpu_texture_create(gpu, &td, &r3d->tex_shadow_near) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        r3d->shadow_far_alloc = r3d->cfg.shadow_map_size;
        r3d->shadow_near_alloc = r3d->near_shadow_size;
    }

    /* Samplers */
    memset(&sd, 0, sizeof(sd));
    sd.min_filter = SAGE_GPU_FILTER_LINEAR;
    sd.mag_filter = SAGE_GPU_FILTER_LINEAR;
    sd.mip_filter = SAGE_GPU_FILTER_LINEAR;
    sd.address_u = sd.address_v = sd.address_w = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
    if (sage_gpu_sampler_create(gpu, &sd, &r3d->samp_linear) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }
    sd.min_filter = sd.mag_filter = sd.mip_filter = SAGE_GPU_FILTER_LINEAR;
    sd.address_u = sd.address_v = sd.address_w = SAGE_GPU_ADDRESS_REPEAT;
    if (sage_gpu_sampler_create(gpu, &sd, &r3d->samp_repeat) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }
    sd.min_filter = sd.mag_filter = sd.mip_filter = SAGE_GPU_FILTER_NEAREST;
    sd.address_u = sd.address_v = sd.address_w = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
    if (sage_gpu_sampler_create(gpu, &sd, &r3d->samp_shadow) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Built-in 1x1 fallback textures: white albedo/ORM, flat +Z normal, black HDR env */
    {
        static const uint8_t white_px[4] = {255u, 255u, 255u, 255u};
        static const uint8_t flat_n_px[4] = {128u, 128u, 255u, 255u};
        static const uint16_t black_f16[4] = {0u, 0u, 0u, 0x3C00u};
        SageGpuTextureDesc td;
        memset(&td, 0, sizeof(td));
        td.width = 1u;
        td.height = 1u;
        td.mip_levels = 1u;
        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
        if (sage_gpu_texture_create(gpu, &td, &r3d->tex_white) != SAGE_OK ||
            sage_gpu_texture_upload(gpu, r3d->tex_white, white_px, sizeof(white_px)) != SAGE_OK ||
            sage_gpu_texture_create(gpu, &td, &r3d->tex_flat_normal) != SAGE_OK ||
            sage_gpu_texture_upload(gpu, r3d->tex_flat_normal, flat_n_px, sizeof(flat_n_px)) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        if (sage_gpu_texture_create(gpu, &td, &r3d->tex_env_fallback) != SAGE_OK ||
            sage_gpu_texture_upload(gpu, r3d->tex_env_fallback, black_f16, sizeof(black_f16)) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        /* M16 built-in 16x16 RGBA16F GGX DFG + Kulla-Conty + Charlie Sheen LUT (always valid at binding 10) */
        {
            const uint32_t lut_n = 16u;
            float lut_f32[16u * 16u * 4u];
            uint16_t lut_f16[16u * 16u * 4u];
            uint32_t k;
            if (sage_bsdf_bake_dfg_sheen_lut(lut_n, lut_n, 16u, lut_f32) == SAGE_OK) {
                for (k = 0u; k < lut_n * lut_n * 4u; ++k) {
                    lut_f16[k] = sage_f32_to_f16(lut_f32[k]);
                }
                td.width = lut_n;
                td.height = lut_n;
                td.mip_levels = 1u;
                td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
                td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
                if (sage_gpu_texture_create(gpu, &td, &r3d->tex_bsdf_lut) != SAGE_OK ||
                    sage_gpu_texture_upload(gpu, r3d->tex_bsdf_lut, lut_f16, sizeof(lut_f16)) != SAGE_OK) {
                    sage_r3d_destroy(r3d);
                    return NULL;
                }
                r3d->has_bsdf_lut = 1;
            }
            /* M17 built-in 16x16 RGBA16F Pre-Integrated Burley Curvature SSS LUT (valid at binding 11 on opaque/SSS) */
            if (sage_bssrdf_bake_preintegrated_lut(lut_n, lut_n, lut_f32) == SAGE_OK) {
                for (k = 0u; k < lut_n * lut_n * 4u; ++k) {
                    lut_f16[k] = sage_f32_to_f16(lut_f32[k]);
                }
                td.width = lut_n;
                td.height = lut_n;
                td.mip_levels = 1u;
                td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
                td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
                if (sage_gpu_texture_create(gpu, &td, &r3d->tex_sss_lut) != SAGE_OK ||
                    sage_gpu_texture_upload(gpu, r3d->tex_sss_lut, lut_f16, sizeof(lut_f16)) != SAGE_OK) {
                    sage_r3d_destroy(r3d);
                    return NULL;
                }
            }
        }
    }

    /* Uniform & debug vertex buffers (batch UBOs allocated lazily on demand) */
    memset(&bd, 0, sizeof(bd));
    bd.size_bytes = sizeof(SageR3DFrameUbo);
    bd.usage = SAGE_GPU_BUFFER_UNIFORM;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &bd, &r3d->ubo_frame) != SAGE_OK ||
        sage_gpu_buffer_create(gpu, &bd, &r3d->ubo_frame_near) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }
    bd.size_bytes = sizeof(SageR3DMaterialTableUbo);
    bd.usage = SAGE_GPU_BUFFER_UNIFORM;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &bd, &r3d->ubo_materials) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }
    (void)sage_gpu_buffer_upload(gpu, r3d->ubo_materials, 0u, r3d->frame_mat_table, sizeof(r3d->frame_mat_table));
    bd.size_bytes = sizeof(SageR3DSssUbo);
    bd.usage = SAGE_GPU_BUFFER_UNIFORM;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &bd, &r3d->ubo_sss_h) != SAGE_OK ||
        sage_gpu_buffer_create(gpu, &bd, &r3d->ubo_sss_v) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }
    bd.size_bytes = (uint64_t)SAGE_R3D_MAX_DEBUG_LINES * 2u * sizeof(SageR3DDebugVert);
    bd.usage = SAGE_GPU_BUFFER_VERTEX;
    if (sage_gpu_buffer_create(gpu, &bd, &r3d->vb_debug) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Compile / create all 8 GPU shaders */
    {
        SageGpuShaderDesc d;
        if (sage_asset_fill_gpu_shader_desc(&shaders->shadow_vs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_shadow_vs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->shadow_fs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_shadow_fs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->pbr_vs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_pbr_vs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->pbr_fs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_pbr_fs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->debug_vs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_debug_vs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->debug_fs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_debug_fs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->post_vs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_post_vs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->post_fs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_post_fs) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        if (shaders->depth_vs.spirv_word_count > 0u || shaders->depth_vs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->depth_vs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_depth_vs);
            }
        }
        if (shaders->pbr_cutout_fs.spirv_word_count > 0u || shaders->pbr_cutout_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->pbr_cutout_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_pbr_cutout_fs);
            }
        }
        if (shaders->pbr_trans_fs.spirv_word_count > 0u || shaders->pbr_trans_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->pbr_trans_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_pbr_trans_fs);
            }
        }
        if (shaders->blur_vs.spirv_word_count > 0u || shaders->blur_vs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->blur_vs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_blur_vs);
            }
        }
        if (shaders->blur_fs.spirv_word_count > 0u || shaders->blur_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->blur_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_blur_fs);
            }
        }
        if (shaders->pbr_sss_diff_fs.spirv_word_count > 0u || shaders->pbr_sss_diff_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->pbr_sss_diff_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_pbr_sss_diff_fs);
            }
        }
        if (shaders->pbr_sss_spec_fs.spirv_word_count > 0u || shaders->pbr_sss_spec_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->pbr_sss_spec_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_pbr_sss_spec_fs);
            }
        }
        if (shaders->ssss_fs.spirv_word_count > 0u || shaders->ssss_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->ssss_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_ssss_fs);
            }
        }
        /* M22 optional temporal shaders. */
        if (shaders->taa_fs.spirv_word_count > 0u || shaders->taa_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->taa_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_taa_fs);
            }
        }
        if (shaders->velocity_vs.spirv_word_count > 0u || shaders->velocity_vs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->velocity_vs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_vel_vs);
            }
        }
        if (shaders->velocity_fs.spirv_word_count > 0u || shaders->velocity_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->velocity_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_vel_fs);
            }
        }
        if (shaders->dof_fs.spirv_word_count > 0u || shaders->dof_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->dof_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_dof_fs);
            }
        }
        if (shaders->mblur_fs.spirv_word_count > 0u || shaders->mblur_fs.glsl330_source) {
            if (sage_asset_fill_gpu_shader_desc(&shaders->mblur_fs, NULL, NULL, &d) == SAGE_OK) {
                (void)sage_gpu_shader_create(gpu, &d, &r3d->sh_mblur_fs);
            }
        }
    }

    /* Render Pass 1: Depth-only Sun Shadow Map (STORE -> DEPTH_STENCIL_READ_ONLY) */
    memset(&rpd, 0, sizeof(rpd));
    rpd.color_attachment_count = 0u;
    rpd.has_depth_attachment = 1;
    rpd.depth_attachment.format = SAGE_GPU_FORMAT_D32_FLOAT;
    rpd.depth_attachment.load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rpd.depth_attachment.store_op = SAGE_GPU_STORE_OP_STORE;
    if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_shadow) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Render Pass 2: HDR PBR + Debug (RGBA16F stored + D32F transient DONT_CARE) */
    memset(&rpd, 0, sizeof(rpd));
    rpd.color_attachment_count = 1u;
    rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    rpd.has_depth_attachment = 1;
    rpd.depth_attachment.format = SAGE_GPU_FORMAT_D32_FLOAT;
    rpd.depth_attachment.load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rpd.depth_attachment.store_op = SAGE_GPU_STORE_OP_DONT_CARE;
    rpd.depth_attachment.is_transient = 1;
    if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_hdr) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Render Pass 2 (Transmissive frame variant): HDR PBR storing D32F for Pass 2G depth testing */
    rpd.depth_attachment.store_op = SAGE_GPU_STORE_OP_STORE;
    rpd.depth_attachment.is_transient = 0;
    if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_hdr_store_depth) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Render Pass 2G / 2J: LOAD color + LOAD depth -> STORE both (allows SSSS spec + BTDF in same frame) */
    rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_LOAD;
    rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    rpd.depth_attachment.load_op = SAGE_GPU_LOAD_OP_LOAD;
    rpd.depth_attachment.store_op = SAGE_GPU_STORE_OP_STORE;
    rpd.depth_attachment.is_transient = 0;
    if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_hdr_trans) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Render Pass 2F: Half-res Kawase HDR Background Blur for frosted BTDF transmission */
    memset(&rpd, 0, sizeof(rpd));
    rpd.color_attachment_count = 1u;
    rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_DONT_CARE;
    rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_blur) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Render Pass 3: Single-Pass Combined Post-Processing -> Swapchain / RGBA8 */
    memset(&rpd, 0, sizeof(rpd));
    rpd.color_attachment_count = 1u;
    rpd.color_attachments[0].format = r3d->cfg.use_swapchain
                                          ? SAGE_GPU_FORMAT_BGRA8_UNORM
                                          : SAGE_GPU_FORMAT_RGBA8_UNORM;
    rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_DONT_CARE;
    rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    rpd.color_attachments[0].is_swapchain = r3d->cfg.use_swapchain;
    if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_post) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 1: Shadow */
    memset(&pd, 0, sizeof(pd));
    pd.vertex_shader = r3d->sh_shadow_vs;
    pd.fragment_shader = r3d->sh_shadow_fs;
    pd.render_pass = r3d->rp_shadow;
    pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 1;
    pd.depth_write = 1;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
    pd.vertex_stride_bytes = sizeof(SageMeshVertex);
    pd.vertex_attribute_count = 3u;
    pd.vertex_attributes[0].location = 0u; pd.vertex_attributes[0].offset_bytes = 0u;  pd.vertex_attributes[0].component_count = 3u;
    pd.vertex_attributes[1].location = 1u; pd.vertex_attributes[1].offset_bytes = 12u; pd.vertex_attributes[1].component_count = 3u;
    pd.vertex_attributes[2].location = 2u; pd.vertex_attributes[2].offset_bytes = 24u; pd.vertex_attributes[2].component_count = 2u;
    pd.uniform_buffer_count = 2u;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_shadow) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 1b: On-Tile Depth-Only Pre-Pass (VK_COLOR_COMPONENT_FLAG_BITS_NONE / glColorMask FALSE) */
    pd.vertex_shader = (r3d->sh_depth_vs != SAGE_GPU_INVALID_HANDLE) ? r3d->sh_depth_vs : r3d->sh_pbr_vs;
    pd.fragment_shader = r3d->sh_shadow_fs;
    pd.render_pass = r3d->rp_hdr;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 1;
    pd.depth_write = 1;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS;
    pd.color_write_disable = 1;
    pd.sampled_texture_count = 0u;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_depth_prepass) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 2: Forward+ Opaque PBR (NO discard -> hardware Early-Z / Metal HSR / Mali FPK!)
     * Bindings: UBOs 0 (frame), 1 (batch), 2 (M16 material table); Textures 3..16
     * (11 core samplers + M24 probe SH/depth atlases and the local reflection probe
     * + M25 decal data and atlas: 14 sampled textures, within GLES/Metal's 16). */
    pd.vertex_shader = r3d->sh_pbr_vs;
    pd.fragment_shader = r3d->sh_pbr_fs;
    pd.render_pass = r3d->rp_hdr;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 1;
    pd.depth_write = 1;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
    pd.color_write_disable = 0;
    pd.blend_enable = 0;
    pd.uniform_buffer_count = 3u;
    pd.sampled_texture_count = 14u;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 2b: Forward+ Opaque PBR after Depth Pre-Pass (depth_write=0, LEQUAL -> 100% Early-Z reject) */
    pd.depth_write = 0;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr_prepass) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 2c: Alpha-Cutout PBR (foliage/lace with discard, drawn AFTER opaque so walls Early-Z reject it) */
    pd.fragment_shader = (r3d->sh_pbr_cutout_fs != SAGE_GPU_INVALID_HANDLE) ? r3d->sh_pbr_cutout_fs : r3d->sh_pbr_fs;
    pd.depth_write = 1;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
    pd.blend_enable = 0;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr_cutout) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 2d: Translucent PBR (alpha-blended, depth_write=0, sorted back-to-front after sky) */
    pd.fragment_shader = r3d->sh_pbr_fs;
    pd.depth_write = 0;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
    pd.blend_enable = 1;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr_translucent) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 2e: BTDF Refractive / Transmissive PBR (samples blurred HDR background u_tex11) */
    if (r3d->sh_pbr_trans_fs != SAGE_GPU_INVALID_HANDLE &&
        r3d->sh_blur_vs != SAGE_GPU_INVALID_HANDLE &&
        r3d->sh_blur_fs != SAGE_GPU_INVALID_HANDLE) {
        SageGpuGraphicsPipelineDesc bpd;
        pd.fragment_shader = r3d->sh_pbr_trans_fs;
        pd.render_pass = r3d->rp_hdr_trans;
        pd.depth_write = 0;
        pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
        pd.blend_enable = 0; /* Shader outputs premixed reflection + refracted background */
        if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr_transmissive) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        memset(&bpd, 0, sizeof(bpd));
        bpd.vertex_shader = r3d->sh_blur_vs;
        bpd.fragment_shader = r3d->sh_blur_fs;
        bpd.render_pass = r3d->rp_blur;
        bpd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        bpd.cull_mode = SAGE_GPU_CULL_NONE;
        bpd.push_constant_size = sizeof(SageR3DBlurPush);
        bpd.sampled_texture_count = 1u;
        if (sage_gpu_graphics_pipeline_create(gpu, &bpd, &r3d->pipe_blur) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        r3d->has_trans_pipelines = 1;
    }

    /* Pipeline 2f/2g/2h: M17 Desktop Separable Screen-Space Subsurface Scattering (Jimenez 2015) */
    if (r3d->sh_pbr_sss_diff_fs != SAGE_GPU_INVALID_HANDLE &&
        r3d->sh_pbr_sss_spec_fs != SAGE_GPU_INVALID_HANDLE &&
        r3d->sh_ssss_fs != SAGE_GPU_INVALID_HANDLE &&
        r3d->sh_blur_vs != SAGE_GPU_INVALID_HANDLE) {
        SageGpuGraphicsPipelineDesc spd;
        pd.fragment_shader = r3d->sh_pbr_sss_diff_fs;
        pd.render_pass = r3d->rp_hdr_store_depth;
        pd.depth_write = 1;
        pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
        pd.blend_enable = 0;
        if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr_sss_diff) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        pd.fragment_shader = r3d->sh_pbr_sss_spec_fs;
        pd.render_pass = r3d->rp_hdr_trans;
        pd.depth_write = 0;
        pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
        pd.blend_enable = 2; /* Additive ONE+ONE: preserves 100% razor-sharp glossy specular! */
        if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_pbr_sss_spec) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        memset(&spd, 0, sizeof(spd));
        spd.vertex_shader = r3d->sh_blur_vs;
        spd.fragment_shader = r3d->sh_ssss_fs;
        spd.render_pass = r3d->rp_blur;
        spd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        spd.cull_mode = SAGE_GPU_CULL_NONE;
        spd.uniform_buffer_count = 1u;
        spd.sampled_texture_count = 2u;
        if (sage_gpu_graphics_pipeline_create(gpu, &spd, &r3d->pipe_ssss) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }
        r3d->has_sss_pipelines = 1;
    }

    /* Pipeline 3: 3D Debug Lines (depth-tested line list) */
    memset(&pd, 0, sizeof(pd));
    pd.vertex_shader = r3d->sh_debug_vs;
    pd.fragment_shader = r3d->sh_debug_fs;
    pd.render_pass = r3d->rp_hdr;
    pd.topology = SAGE_GPU_TOPOLOGY_LINE_LIST;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 1;
    pd.depth_write = 0;
    pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
    pd.vertex_stride_bytes = sizeof(SageR3DDebugVert);
    pd.vertex_attribute_count = 2u;
    pd.vertex_attributes[0].location = 0u; pd.vertex_attributes[0].offset_bytes = 0u;  pd.vertex_attributes[0].component_count = 3u;
    pd.vertex_attributes[1].location = 1u; pd.vertex_attributes[1].offset_bytes = 12u; pd.vertex_attributes[1].component_count = 3u;
    pd.uniform_buffer_count = 1u;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_debug) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 4: Combined HDR Post-Processing (+ optional GTAO depth input at binding 1) */
    memset(&pd, 0, sizeof(pd));
    pd.vertex_shader = r3d->sh_post_vs;
    pd.fragment_shader = r3d->sh_post_fs;
    pd.render_pass = r3d->rp_post;
    pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.push_constant_size = sizeof(SageR3DPostPush);
    pd.sampled_texture_count = 2u;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_post) != SAGE_OK) {
        sage_r3d_destroy(r3d);
        return NULL;
    }

    /* Pipeline 5 (M22): TAA / TAAU resolve into the output-res history, and the
     * optional per-object motion pass. Missing shaders leave TAA unavailable. */
    if (r3d->sh_taa_fs != SAGE_GPU_INVALID_HANDLE && r3d->sh_blur_vs != SAGE_GPU_INVALID_HANDLE) {
        SageGpuBufferDesc tbd;
        memset(&rpd, 0, sizeof(rpd));
        rpd.color_attachment_count = 1u;
        rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_DONT_CARE;
        rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
        memset(&tbd, 0, sizeof(tbd));
        tbd.size_bytes = sizeof(SageR3DTaaUbo);
        tbd.usage = SAGE_GPU_BUFFER_UNIFORM;
        tbd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
        memset(&pd, 0, sizeof(pd));
        pd.vertex_shader = r3d->sh_blur_vs;
        pd.fragment_shader = r3d->sh_taa_fs;
        pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        pd.cull_mode = SAGE_GPU_CULL_NONE;
        pd.uniform_buffer_count = 1u;
        pd.sampled_texture_count = 4u;
        if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_taa) == SAGE_OK &&
            sage_gpu_buffer_create(gpu, &tbd, &r3d->ubo_taa) == SAGE_OK) {
            pd.render_pass = r3d->rp_taa;
            if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_taa) == SAGE_OK) {
                r3d->has_taa_pipelines = 1;
            }
        }
        if (r3d->has_taa_pipelines && r3d->sh_vel_vs != SAGE_GPU_INVALID_HANDLE &&
            r3d->sh_vel_fs != SAGE_GPU_INVALID_HANDLE) {
            memset(&rpd, 0, sizeof(rpd));
            rpd.color_attachment_count = 1u;
            rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
            rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
            rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
            rpd.has_depth_attachment = 1;
            rpd.depth_attachment.format = SAGE_GPU_FORMAT_D32_FLOAT;
            rpd.depth_attachment.load_op = SAGE_GPU_LOAD_OP_CLEAR;
            rpd.depth_attachment.store_op = SAGE_GPU_STORE_OP_DONT_CARE;
            rpd.depth_attachment.is_transient = 1;
            tbd.size_bytes = sizeof(SageR3DVelocityUbo);
            memset(&pd, 0, sizeof(pd));
            pd.vertex_shader = r3d->sh_vel_vs;
            pd.fragment_shader = r3d->sh_vel_fs;
            pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
            pd.cull_mode = SAGE_GPU_CULL_NONE;
            pd.depth_test = 1;
            pd.depth_write = 1;
            pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
            pd.vertex_stride_bytes = sizeof(SageMeshVertex);
            pd.vertex_attribute_count = 3u;
            pd.vertex_attributes[0].location = 0u; pd.vertex_attributes[0].offset_bytes = 0u;  pd.vertex_attributes[0].component_count = 3u;
            pd.vertex_attributes[1].location = 1u; pd.vertex_attributes[1].offset_bytes = 12u; pd.vertex_attributes[1].component_count = 3u;
            pd.vertex_attributes[2].location = 2u; pd.vertex_attributes[2].offset_bytes = 24u; pd.vertex_attributes[2].component_count = 2u;
            pd.uniform_buffer_count = 2u;
            if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_velocity) == SAGE_OK &&
                sage_gpu_buffer_create(gpu, &tbd, &r3d->ubo_velocity) == SAGE_OK) {
                pd.render_pass = r3d->rp_velocity;
                if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_velocity) == SAGE_OK) {
                    r3d->has_velocity_pipelines = 1;
                }
            }
        }
    }

    /* Pipelines 6/7 (M23): DoF gather and motion-blur reconstruction, fullscreen
     * passes reusing the blur vertex shader. Missing shaders leave them unavailable. */
    if (r3d->sh_blur_vs != SAGE_GPU_INVALID_HANDLE) {
        SageGpuBufferDesc cbd;
        int k;
        for (k = 0; k < 2; ++k) {
            SageGpuShader fs = (k == 0) ? r3d->sh_dof_fs : r3d->sh_mblur_fs;
            SageGpuRenderPass* rp = (k == 0) ? &r3d->rp_dof : &r3d->rp_mblur;
            SageGpuPipeline* pipe = (k == 0) ? &r3d->pipe_dof : &r3d->pipe_mblur;
            SageGpuBuffer* ubo = (k == 0) ? &r3d->ubo_dof : &r3d->ubo_mblur;
            int* has = (k == 0) ? &r3d->has_dof_pipelines : &r3d->has_mblur_pipelines;
            if (fs == SAGE_GPU_INVALID_HANDLE) continue;
            memset(&rpd, 0, sizeof(rpd));
            rpd.color_attachment_count = 1u;
            rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
            rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_DONT_CARE;
            rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
            memset(&cbd, 0, sizeof(cbd));
            cbd.size_bytes = (k == 0) ? sizeof(SageR3DDofUbo) : sizeof(SageR3DMotionBlurUbo);
            cbd.usage = SAGE_GPU_BUFFER_UNIFORM;
            cbd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
            memset(&pd, 0, sizeof(pd));
            pd.vertex_shader = r3d->sh_blur_vs;
            pd.fragment_shader = fs;
            pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
            pd.cull_mode = SAGE_GPU_CULL_NONE;
            pd.uniform_buffer_count = 1u;
            pd.sampled_texture_count = (k == 0) ? 2u : 3u;
            if (sage_gpu_render_pass_create(gpu, &rpd, rp) == SAGE_OK &&
                sage_gpu_buffer_create(gpu, &cbd, ubo) == SAGE_OK) {
                pd.render_pass = *rp;
                if (sage_gpu_graphics_pipeline_create(gpu, &pd, pipe) == SAGE_OK) {
                    *has = 1;
                }
            }
        }
    }

    /* Optional M5 Volumetric Sky + Bilateral Upsample Pipelines & Baked Noise Atlas */
    if ((shaders->sky_vol_vs.spirv_word_count > 0u || shaders->sky_vol_vs.glsl330_source) &&
        (shaders->sky_vol_fs.spirv_word_count > 0u || shaders->sky_vol_fs.glsl330_source) &&
        (shaders->sky_comp_vs.spirv_word_count > 0u || shaders->sky_comp_vs.glsl330_source) &&
        (shaders->sky_comp_fs.spirv_word_count > 0u || shaders->sky_comp_fs.glsl330_source)) {
        SageGpuShaderDesc d;
        SageGpuTextureDesc td;
        uint8_t* noise_px = NULL;
        uint8_t* cloud_px = NULL;

        memset(&bd, 0, sizeof(bd));
        bd.size_bytes = sizeof(SageSkyGpuUbo);
        bd.usage = SAGE_GPU_BUFFER_UNIFORM;
        bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
        if (sage_gpu_buffer_create(gpu, &bd, &r3d->ubo_sky) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }

        if (sage_asset_fill_gpu_shader_desc(&shaders->sky_vol_vs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_sky_vol_vs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->sky_vol_fs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_sky_vol_fs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->sky_comp_vs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_sky_comp_vs) != SAGE_OK ||
            sage_asset_fill_gpu_shader_desc(&shaders->sky_comp_fs, NULL, NULL, &d) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &d, &r3d->sh_sky_comp_fs) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }

        memset(&rpd, 0, sizeof(rpd));
        rpd.color_attachment_count = 1u;
        rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_DONT_CARE;
        rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
        if (sage_gpu_render_pass_create(gpu, &rpd, &r3d->rp_sky_vol) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }

        memset(&pd, 0, sizeof(pd));
        pd.vertex_shader = r3d->sh_sky_vol_vs;
        pd.fragment_shader = r3d->sh_sky_vol_fs;
        pd.render_pass = r3d->rp_sky_vol;
        pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        pd.cull_mode = SAGE_GPU_CULL_NONE;
        pd.uniform_buffer_count = 1u;
        pd.sampled_texture_count = 3u;
        if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_sky_vol) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }

        memset(&pd, 0, sizeof(pd));
        pd.vertex_shader = r3d->sh_sky_comp_vs;
        pd.fragment_shader = r3d->sh_sky_comp_fs;
        pd.render_pass = r3d->rp_hdr;
        pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        pd.cull_mode = SAGE_GPU_CULL_NONE;
        pd.depth_test = 1;
        pd.depth_write = 0;
        pd.depth_compare = SAGE_GPU_COMPARE_LESS_OR_EQUAL;
        pd.push_constant_size = 16u;
        pd.sampled_texture_count = 1u;
        if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r3d->pipe_sky_comp) != SAGE_OK) {
            sage_r3d_destroy(r3d);
            return NULL;
        }

        noise_px = (uint8_t*)sage_alloc(&alloc, (size_t)SAGE_SKY_NOISE_ATLAS_SIZE * SAGE_SKY_NOISE_ATLAS_SIZE * 4u);
        cloud_px = (uint8_t*)sage_alloc(&alloc, (size_t)SAGE_SKY_CLOUD_MAP_SIZE * SAGE_SKY_CLOUD_MAP_SIZE * 4u);
        if (!noise_px || !cloud_px) {
            sage_free(&alloc, noise_px);
            sage_free(&alloc, cloud_px);
            sage_r3d_destroy(r3d);
            return NULL;
        }
        sage_sky_bake_noise_atlas(noise_px, 0x5A6E0001u);
        sage_sky_bake_cloud_map(cloud_px, 0x5A6E0002u);

        memset(&td, 0, sizeof(td));
        td.width = SAGE_SKY_NOISE_ATLAS_SIZE;
        td.height = SAGE_SKY_NOISE_ATLAS_SIZE;
        td.mip_levels = 1u;
        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
        if (sage_gpu_texture_create(gpu, &td, &r3d->tex_noise_atlas) != SAGE_OK ||
            sage_gpu_texture_upload(gpu, r3d->tex_noise_atlas, noise_px,
                                    (size_t)td.width * td.height * 4u) != SAGE_OK) {
            sage_free(&alloc, noise_px);
            sage_free(&alloc, cloud_px);
            sage_r3d_destroy(r3d);
            return NULL;
        }

        td.width = SAGE_SKY_CLOUD_MAP_SIZE;
        td.height = SAGE_SKY_CLOUD_MAP_SIZE;
        if (sage_gpu_texture_create(gpu, &td, &r3d->tex_cloud_map) != SAGE_OK ||
            sage_gpu_texture_upload(gpu, r3d->tex_cloud_map, cloud_px,
                                    (size_t)td.width * td.height * 4u) != SAGE_OK) {
            sage_free(&alloc, noise_px);
            sage_free(&alloc, cloud_px);
            sage_r3d_destroy(r3d);
            return NULL;
        }

        sage_free(&alloc, noise_px);
        sage_free(&alloc, cloud_px);
        r3d->has_sky_pipelines = 1;
    }

    return r3d;
}

void sage_r3d_destroy(SageRender3D* r3d) {
    uint32_t i;
    SageAllocator alloc;
    if (!r3d) return;
    alloc = r3d->allocator;

    sage_r3d_pick_clear(r3d);
    sage_free(&alloc, r3d->pick_meshes);

    if (r3d->gpu) {
        sage_gpu_device_wait_idle(r3d->gpu);
        for (i = 0u; i < SAGE_R3D_MAX_MESHES; ++i) {
            if (r3d->meshes[i].occupied) {
                sage_gpu_buffer_destroy(r3d->gpu, r3d->meshes[i].vb);
                sage_gpu_buffer_destroy(r3d->gpu, r3d->meshes[i].ib);
            }
        }
        for (i = 0u; i < SAGE_R3D_MAX_TEXTURES; ++i) {
            if (r3d->textures[i].occupied && r3d->textures[i].tex != SAGE_GPU_INVALID_HANDLE) {
                sage_gpu_texture_destroy(r3d->gpu, r3d->textures[i].tex);
            }
        }
        destroy_size_targets(r3d);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_noise_atlas);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_cloud_map);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_shadow);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_shadow_near);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_white);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_flat_normal);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_fallback);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_hdr);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_irr);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_bsdf_lut);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_sss_lut);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_probe_sh);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_probe_depth);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_refl_rad);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_decal_data);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_decal_atlas);
        sage_gpu_sampler_destroy(r3d->gpu, r3d->samp_linear);
        sage_gpu_sampler_destroy(r3d->gpu, r3d->samp_repeat);
        sage_gpu_sampler_destroy(r3d->gpu, r3d->samp_shadow);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_frame);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_frame_near);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_materials);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_sss_h);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_sss_v);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_sky);
        for (i = 0u; i < SAGE_R3D_MAX_BATCH_UBOS; ++i) {
            if (r3d->ubo_batches[i] != SAGE_GPU_INVALID_HANDLE) {
                sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_batches[i]);
            }
        }
        sage_gpu_buffer_destroy(r3d->gpu, r3d->vb_debug);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_sky_vol);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_sky_comp);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_shadow);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_depth_prepass);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr_prepass);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr_cutout);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr_translucent);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr_transmissive);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr_sss_diff);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_pbr_sss_spec);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_ssss);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_blur);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_debug);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_post);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_taa);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_velocity);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_dof);
        sage_gpu_pipeline_destroy(r3d->gpu, r3d->pipe_mblur);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_taa);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_velocity);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_dof);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_mblur);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_taa);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_velocity);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_dof);
        sage_gpu_buffer_destroy(r3d->gpu, r3d->ubo_mblur);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_taa_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_vel_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_vel_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_dof_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_mblur_fs);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_sky_vol);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_shadow);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_hdr);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_hdr_store_depth);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_hdr_trans);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_blur);
        sage_gpu_render_pass_destroy(r3d->gpu, r3d->rp_post);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_sky_vol_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_sky_vol_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_sky_comp_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_sky_comp_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_shadow_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_shadow_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_depth_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_pbr_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_pbr_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_pbr_cutout_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_pbr_trans_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_pbr_sss_diff_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_pbr_sss_spec_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_ssss_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_blur_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_blur_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_debug_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_debug_fs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_post_vs);
        sage_gpu_shader_destroy(r3d->gpu, r3d->sh_post_fs);
    }

    sage_free(&alloc, r3d->items);
    sage_free(&alloc, r3d->inst_scratch);
    sage_free(&alloc, r3d->debug_verts);
    sage_free(&alloc, r3d->decals);
    sage_free(&alloc, r3d->decal_data);
    sage_free(&alloc, r3d->decal_data_prev);
    sage_free(&alloc, r3d->decal_scratch);
    sage_free(&alloc, r3d->decal_ranges);
    sage_free(&alloc, r3d->decal_atlas);
    sage_free(&alloc, r3d);
}

SageResult sage_r3d_resize(SageRender3D* r3d, int32_t width, int32_t height) {
    if (!r3d || width <= 0 || height <= 0) return SAGE_ERR_ARGUMENT;
    if (width == r3d->cfg.width && height == r3d->cfg.height) return SAGE_OK;
    sage_gpu_device_wait_idle(r3d->gpu);
    return create_size_targets(r3d, width, height);
}

void sage_r3d_set_depth_prepass(SageRender3D* r3d, int32_t enabled) {
    if (!r3d) return;
    r3d->cfg.enable_depth_prepass = enabled ? 1 : 0;
    r3d->q_requested.depth_prepass = enabled ? 1 : 0;
    r3d->q_active.depth_prepass = enabled ? 1 : 0;
    r3d->prepass_on = enabled ? 1 : 0;
}

void sage_r3d_set_volumetric_pass(SageRender3D* r3d,
                                  SageR3DVolumetricFn fn,
                                  void* user_data) {
    if (!r3d) return;
    r3d->volumetric_fn = fn;
    r3d->volumetric_ud = fn ? user_data : NULL;
}

/* =========================================================================
 * Mesh Creation (SAGEMSH2 & Procedural Primitives)
 * =========================================================================*/
static SageResult create_mesh_raw(SageRender3D* r3d,
                                  const SageMeshVertex* verts,
                                  uint32_t vcount,
                                  const uint32_t* indices,
                                  uint32_t icount,
                                  const float aabb_min[3],
                                  const float aabb_max[3],
                                  SageMesh3D* out_mesh) {
    uint32_t slot = SAGE_R3D_MAX_MESHES;
    uint32_t i;
    SageGpuBufferDesc bd;
    SageGpuBuffer vb = 0u, ib = 0u;

    if (!r3d || !verts || !indices || vcount == 0u || icount == 0u || !out_mesh) {
        return SAGE_ERR_ARGUMENT;
    }
    for (i = 0u; i < SAGE_R3D_MAX_MESHES; ++i) {
        if (!r3d->meshes[i].occupied) { slot = i; break; }
    }
    if (slot == SAGE_R3D_MAX_MESHES) return SAGE_ERR_LIMIT;

    memset(&bd, 0, sizeof(bd));
    bd.size_bytes = (uint64_t)vcount * sizeof(SageMeshVertex);
    bd.usage = SAGE_GPU_BUFFER_VERTEX | SAGE_GPU_BUFFER_TRANSFER_DST;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    bd.initial_data = verts;
    if (sage_gpu_buffer_create(r3d->gpu, &bd, &vb) != SAGE_OK) return SAGE_ERR_RENDER;

    bd.size_bytes = (uint64_t)icount * sizeof(uint32_t);
    bd.usage = SAGE_GPU_BUFFER_INDEX | SAGE_GPU_BUFFER_TRANSFER_DST;
    bd.initial_data = indices;
    if (sage_gpu_buffer_create(r3d->gpu, &bd, &ib) != SAGE_OK) {
        sage_gpu_buffer_destroy(r3d->gpu, vb);
        return SAGE_ERR_RENDER;
    }

    r3d->meshes[slot].occupied = 1;
    r3d->meshes[slot].vb = vb;
    r3d->meshes[slot].ib = ib;
    r3d->meshes[slot].vertex_count = vcount;
    r3d->meshes[slot].index_count = icount;
    memcpy(r3d->meshes[slot].aabb_min, aabb_min, sizeof(float) * 3u);
    memcpy(r3d->meshes[slot].aabb_max, aabb_max, sizeof(float) * 3u);
    *out_mesh = slot + 1u;
    return SAGE_OK;
}

SageResult sage_r3d_mesh_create_from_view(SageRender3D* r3d,
                                          const SageMeshAssetView* view,
                                          SageMesh3D* out_mesh) {
    if (!view || !view->vertices || !view->indices) return SAGE_ERR_ARGUMENT;
    return create_mesh_raw(r3d, view->vertices, view->vertex_count,
                           view->indices, view->index_count,
                           view->aabb_min, view->aabb_max, out_mesh);
}

SageResult sage_r3d_mesh_create_box(SageRender3D* r3d,
                                    float sx, float sy, float sz,
                                    SageMesh3D* out_mesh) {
    const float hx = 0.5f * sx, hy = 0.5f * sy, hz = 0.5f * sz;
    const SageMeshVertex verts[24] = {
        /* +Z */ {{-hx,-hy, hz},{ 0, 0, 1},{0,1}}, {{ hx,-hy, hz},{ 0, 0, 1},{1,1}},
                 {{ hx, hy, hz},{ 0, 0, 1},{1,0}}, {{-hx, hy, hz},{ 0, 0, 1},{0,0}},
        /* -Z */ {{ hx,-hy,-hz},{ 0, 0,-1},{0,1}}, {{-hx,-hy,-hz},{ 0, 0,-1},{1,1}},
                 {{-hx, hy,-hz},{ 0, 0,-1},{1,0}}, {{ hx, hy,-hz},{ 0, 0,-1},{0,0}},
        /* +X */ {{ hx,-hy, hz},{ 1, 0, 0},{0,1}}, {{ hx,-hy,-hz},{ 1, 0, 0},{1,1}},
                 {{ hx, hy,-hz},{ 1, 0, 0},{1,0}}, {{ hx, hy, hz},{ 1, 0, 0},{0,0}},
        /* -X */ {{-hx,-hy,-hz},{-1, 0, 0},{0,1}}, {{-hx,-hy, hz},{-1, 0, 0},{1,1}},
                 {{-hx, hy, hz},{-1, 0, 0},{1,0}}, {{-hx, hy,-hz},{-1, 0, 0},{0,0}},
        /* +Y */ {{-hx, hy, hz},{ 0, 1, 0},{0,1}}, {{ hx, hy, hz},{ 0, 1, 0},{1,1}},
                 {{ hx, hy,-hz},{ 0, 1, 0},{1,0}}, {{-hx, hy,-hz},{ 0, 1, 0},{0,0}},
        /* -Y */ {{-hx,-hy,-hz},{ 0,-1, 0},{0,1}}, {{ hx,-hy,-hz},{ 0,-1, 0},{1,1}},
                 {{ hx,-hy, hz},{ 0,-1, 0},{1,0}}, {{-hx,-hy, hz},{ 0,-1, 0},{0,0}}
    };
    uint32_t idx[36];
    uint32_t f;
    float mn[3] = {-hx, -hy, -hz}, mx[3] = {hx, hy, hz};
    for (f = 0u; f < 6u; ++f) {
        uint32_t b = f * 4u;
        idx[f * 6u + 0u] = b + 0u; idx[f * 6u + 1u] = b + 1u; idx[f * 6u + 2u] = b + 2u;
        idx[f * 6u + 3u] = b + 0u; idx[f * 6u + 4u] = b + 2u; idx[f * 6u + 5u] = b + 3u;
    }
    return create_mesh_raw(r3d, verts, 24u, idx, 36u, mn, mx, out_mesh);
}

SageResult sage_r3d_mesh_create_plane(SageRender3D* r3d,
                                      float width,
                                      float depth,
                                      SageMesh3D* out_mesh) {
    const float hx = 0.5f * width, hz = 0.5f * depth;
    const SageMeshVertex verts[4] = {
        {{-hx, 0.0f,  hz}, {0.0f, 1.0f, 0.0f}, {0.0f, 1.0f}},
        {{ hx, 0.0f,  hz}, {0.0f, 1.0f, 0.0f}, {1.0f, 1.0f}},
        {{ hx, 0.0f, -hz}, {0.0f, 1.0f, 0.0f}, {1.0f, 0.0f}},
        {{-hx, 0.0f, -hz}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f}}
    };
    const uint32_t idx[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
    float mn[3] = {-hx, -0.02f, -hz}, mx[3] = {hx, 0.02f, hz};
    return create_mesh_raw(r3d, verts, 4u, idx, 6u, mn, mx, out_mesh);
}

SageResult sage_r3d_mesh_create_sphere(SageRender3D* r3d,
                                       float radius,
                                       uint32_t stacks,
                                       uint32_t slices,
                                       SageMesh3D* out_mesh) {
    uint32_t vcount, icount, r, s, vi = 0u, ii = 0u;
    SageMeshVertex* verts;
    uint32_t* idx;
    float mn[3] = {-radius, -radius, -radius}, mx[3] = {radius, radius, radius};
    SageResult res;

    if (!r3d || radius <= 0.0f) return SAGE_ERR_ARGUMENT;
    if (stacks < 4u) stacks = 12u;
    if (slices < 6u) slices = 20u;
    vcount = (stacks + 1u) * (slices + 1u);
    icount = stacks * slices * 6u;

    verts = (SageMeshVertex*)sage_alloc(&r3d->allocator, (size_t)vcount * sizeof(SageMeshVertex));
    idx = (uint32_t*)sage_alloc(&r3d->allocator, (size_t)icount * sizeof(uint32_t));
    if (!verts || !idx) {
        sage_free(&r3d->allocator, verts);
        sage_free(&r3d->allocator, idx);
        return SAGE_ERR_NOMEM;
    }

    for (r = 0u; r <= stacks; ++r) {
        float v = (float)r / (float)stacks;
        float phi = v * SAGE_R3D_PI;
        float sp = sinf(phi), cp = cosf(phi);
        for (s = 0u; s <= slices; ++s) {
            float u = (float)s / (float)slices;
            float theta = u * 2.0f * SAGE_R3D_PI;
            float nx = sp * cosf(theta);
            float ny = cp;
            float nz = sp * sinf(theta);
            verts[vi].position[0] = nx * radius;
            verts[vi].position[1] = ny * radius;
            verts[vi].position[2] = nz * radius;
            verts[vi].normal[0] = nx;
            verts[vi].normal[1] = ny;
            verts[vi].normal[2] = nz;
            verts[vi].uv[0] = u;
            verts[vi].uv[1] = v;
            vi++;
        }
    }
    for (r = 0u; r < stacks; ++r) {
        for (s = 0u; s < slices; ++s) {
            uint32_t a = r * (slices + 1u) + s;
            uint32_t b = a + slices + 1u;
            idx[ii++] = a; idx[ii++] = b; idx[ii++] = a + 1u;
            idx[ii++] = a + 1u; idx[ii++] = b; idx[ii++] = b + 1u;
        }
    }

    res = create_mesh_raw(r3d, verts, vcount, idx, icount, mn, mx, out_mesh);
    sage_free(&r3d->allocator, verts);
    sage_free(&r3d->allocator, idx);
    return res;
}

SageResult sage_r3d_mesh_create_cylinder(SageRender3D* r3d,
                                         float radius,
                                         float height,
                                         uint32_t segments,
                                         SageMesh3D* out_mesh) {
    uint32_t vcount, icount, s, vi = 0u, ii = 0u;
    uint32_t side_v, cap_v, row;
    SageMeshVertex* verts;
    uint32_t* idx;
    float hh = 0.5f * height;
    float mn[3], mx[3];
    SageResult res;

    if (!r3d || !out_mesh || radius <= 0.0f || height <= 0.0f) return SAGE_ERR_ARGUMENT;
    if (segments < 3u) segments = 24u;
    if (segments > 256u) segments = 256u;
    side_v = 2u * (segments + 1u);
    cap_v = 2u * (segments + 1u) + 2u; /* top ring+center, bottom ring+center */
    vcount = side_v + cap_v;
    icount = segments * 6u + segments * 3u * 2u;

    verts = (SageMeshVertex*)sage_alloc(&r3d->allocator, (size_t)vcount * sizeof(SageMeshVertex));
    idx = (uint32_t*)sage_alloc(&r3d->allocator, (size_t)icount * sizeof(uint32_t));
    if (!verts || !idx) {
        sage_free(&r3d->allocator, verts);
        sage_free(&r3d->allocator, idx);
        return SAGE_ERR_NOMEM;
    }

    /* Side rows: row 0 = top (+Y), row 1 = bottom (-Y); smooth radial normals. */
    for (row = 0u; row < 2u; ++row) {
        float y = row == 0u ? hh : -hh;
        float v = row == 0u ? 0.0f : 1.0f;
        for (s = 0u; s <= segments; ++s) {
            float u = (float)s / (float)segments;
            float theta = u * 2.0f * SAGE_R3D_PI;
            float nx = cosf(theta);
            float nz = sinf(theta);
            verts[vi].position[0] = nx * radius;
            verts[vi].position[1] = y;
            verts[vi].position[2] = nz * radius;
            verts[vi].normal[0] = nx;
            verts[vi].normal[1] = 0.0f;
            verts[vi].normal[2] = nz;
            verts[vi].uv[0] = u;
            verts[vi].uv[1] = v;
            vi++;
        }
    }
    for (s = 0u; s < segments; ++s) {
        uint32_t a = s;
        uint32_t b = s + segments + 1u;
        idx[ii++] = a; idx[ii++] = b; idx[ii++] = a + 1u;
        idx[ii++] = a + 1u; idx[ii++] = b; idx[ii++] = b + 1u;
    }
    /* Top cap (+Y): ring with up normals, center last. */
    {
        uint32_t top_ring = vi;
        uint32_t top_center;
        for (s = 0u; s <= segments; ++s) {
            float u = (float)s / (float)segments;
            float theta = u * 2.0f * SAGE_R3D_PI;
            float nx = cosf(theta);
            float nz = sinf(theta);
            verts[vi].position[0] = nx * radius;
            verts[vi].position[1] = hh;
            verts[vi].position[2] = nz * radius;
            verts[vi].normal[0] = 0.0f;
            verts[vi].normal[1] = 1.0f;
            verts[vi].normal[2] = 0.0f;
            verts[vi].uv[0] = 0.5f + 0.5f * nx;
            verts[vi].uv[1] = 0.5f + 0.5f * nz;
            vi++;
        }
        top_center = vi;
        verts[vi].position[0] = 0.0f; verts[vi].position[1] = hh; verts[vi].position[2] = 0.0f;
        verts[vi].normal[0] = 0.0f; verts[vi].normal[1] = 1.0f; verts[vi].normal[2] = 0.0f;
        verts[vi].uv[0] = 0.5f; verts[vi].uv[1] = 0.5f;
        vi++;
        for (s = 0u; s < segments; ++s) {
            idx[ii++] = top_center;
            idx[ii++] = top_ring + s + 1u;
            idx[ii++] = top_ring + s;
        }
    }
    /* Bottom cap (-Y): ring with down normals, center last. */
    {
        uint32_t bot_ring = vi;
        uint32_t bot_center;
        for (s = 0u; s <= segments; ++s) {
            float u = (float)s / (float)segments;
            float theta = u * 2.0f * SAGE_R3D_PI;
            float nx = cosf(theta);
            float nz = sinf(theta);
            verts[vi].position[0] = nx * radius;
            verts[vi].position[1] = -hh;
            verts[vi].position[2] = nz * radius;
            verts[vi].normal[0] = 0.0f;
            verts[vi].normal[1] = -1.0f;
            verts[vi].normal[2] = 0.0f;
            verts[vi].uv[0] = 0.5f + 0.5f * nx;
            verts[vi].uv[1] = 0.5f - 0.5f * nz;
            vi++;
        }
        bot_center = vi;
        verts[vi].position[0] = 0.0f; verts[vi].position[1] = -hh; verts[vi].position[2] = 0.0f;
        verts[vi].normal[0] = 0.0f; verts[vi].normal[1] = -1.0f; verts[vi].normal[2] = 0.0f;
        verts[vi].uv[0] = 0.5f; verts[vi].uv[1] = 0.5f;
        vi++;
        for (s = 0u; s < segments; ++s) {
            idx[ii++] = bot_center;
            idx[ii++] = bot_ring + s;
            idx[ii++] = bot_ring + s + 1u;
        }
    }

    mn[0] = -radius; mn[1] = -hh; mn[2] = -radius;
    mx[0] = radius; mx[1] = hh; mx[2] = radius;
    res = create_mesh_raw(r3d, verts, vcount, idx, icount, mn, mx, out_mesh);
    sage_free(&r3d->allocator, verts);
    sage_free(&r3d->allocator, idx);
    return res;
}

void sage_r3d_mesh_destroy(SageRender3D* r3d, SageMesh3D mesh) {
    if (!r3d || mesh == 0u || mesh > SAGE_R3D_MAX_MESHES) return;
    {
        MeshSlot* m = &r3d->meshes[mesh - 1u];
        if (!m->occupied) return;
        sage_gpu_buffer_destroy(r3d->gpu, m->vb);
        sage_gpu_buffer_destroy(r3d->gpu, m->ib);
        memset(m, 0, sizeof(*m));
    }
}

static uint32_t compute_mip_levels(uint32_t w, uint32_t h) {
    uint32_t d = w > h ? w : h;
    uint32_t m = 1u;
    while (d > 1u) { d >>= 1u; m++; }
    return m;
}

SageResult sage_r3d_texture_create_rgba8(SageRender3D* r3d,
                                         uint32_t width,
                                         uint32_t height,
                                         const uint8_t* rgba8_pixels,
                                         SageTexture3D* out_tex) {
    uint32_t slot = SAGE_R3D_MAX_TEXTURES;
    uint32_t i;
    SageGpuTexture tex = SAGE_GPU_INVALID_HANDLE;

    if (!r3d || width == 0u || height == 0u || !rgba8_pixels || !out_tex) {
        return SAGE_ERR_ARGUMENT;
    }
    for (i = 0u; i < SAGE_R3D_MAX_TEXTURES; ++i) {
        if (!r3d->textures[i].occupied) { slot = i; break; }
    }
    if (slot == SAGE_R3D_MAX_TEXTURES) return SAGE_ERR_LIMIT;

    if (!r3d->is_ink) {
        SageGpuTextureDesc td;
        size_t bytes = (size_t)width * (size_t)height * 4u;
        memset(&td, 0, sizeof(td));
        td.width = width;
        td.height = height;
        td.mip_levels = compute_mip_levels(width, height);
        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST | SAGE_GPU_TEXTURE_TRANSFER_SRC;
        if (sage_gpu_texture_create(r3d->gpu, &td, &tex) != SAGE_OK) return SAGE_ERR_RENDER;
        if (sage_gpu_texture_upload(r3d->gpu, tex, rgba8_pixels, bytes) != SAGE_OK) {
            sage_gpu_texture_destroy(r3d->gpu, tex);
            return SAGE_ERR_RENDER;
        }
    }

    r3d->textures[slot].occupied = 1;
    r3d->textures[slot].tex = tex;
    r3d->textures[slot].width = width;
    r3d->textures[slot].height = height;
    *out_tex = slot + 1u;
    return SAGE_OK;
}

void sage_r3d_texture_destroy(SageRender3D* r3d, SageTexture3D tex) {
    if (!r3d || tex == 0u || tex > SAGE_R3D_MAX_TEXTURES) return;
    {
        TexSlot* ts = &r3d->textures[tex - 1u];
        if (!ts->occupied) return;
        if (ts->tex != SAGE_GPU_INVALID_HANDLE) {
            sage_gpu_texture_destroy(r3d->gpu, ts->tex);
        }
        memset(ts, 0, sizeof(*ts));
    }
}

/*
 * S5 authoring hot-reload: re-uploads texture pixels in place, preserving the
 * SageTexture3D handle (and every material binding referencing it). Dimension
 * changes recreate the GPU resource inside the same slot.
 */
SageResult sage_r3d_texture_update_rgba8(SageRender3D* r3d,
                                         SageTexture3D tex,
                                         uint32_t width,
                                         uint32_t height,
                                         const uint8_t* rgba8_pixels) {
    TexSlot* ts;
    size_t bytes;

    if (!r3d || tex == 0u || tex > SAGE_R3D_MAX_TEXTURES ||
        width == 0u || height == 0u || !rgba8_pixels)
        return SAGE_ERR_ARGUMENT;
    ts = &r3d->textures[tex - 1u];
    if (!ts->occupied) return SAGE_ERR_NOT_FOUND;
    bytes = (size_t)width * (size_t)height * 4u;

    if (r3d->is_ink) {
        ts->width = width;
        ts->height = height;
        return SAGE_OK;
    }

    if (ts->width == width && ts->height == height &&
        ts->tex != SAGE_GPU_INVALID_HANDLE) {
        if (sage_gpu_texture_upload(r3d->gpu, ts->tex, rgba8_pixels, bytes) != SAGE_OK)
            return SAGE_ERR_RENDER;
        return SAGE_OK;
    }

    {
        SageGpuTextureDesc td;
        SageGpuTexture fresh = SAGE_GPU_INVALID_HANDLE;
        memset(&td, 0, sizeof(td));
        td.width = width;
        td.height = height;
        td.mip_levels = compute_mip_levels(width, height);
        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST | SAGE_GPU_TEXTURE_TRANSFER_SRC;
        if (sage_gpu_texture_create(r3d->gpu, &td, &fresh) != SAGE_OK)
            return SAGE_ERR_RENDER;
        if (sage_gpu_texture_upload(r3d->gpu, fresh, rgba8_pixels, bytes) != SAGE_OK) {
            sage_gpu_texture_destroy(r3d->gpu, fresh);
            return SAGE_ERR_RENDER;
        }
        if (ts->tex != SAGE_GPU_INVALID_HANDLE)
            sage_gpu_texture_destroy(r3d->gpu, ts->tex);
        ts->tex = fresh;
        ts->width = width;
        ts->height = height;
    }
    return SAGE_OK;
}

/* =========================================================================
 * S7 editor pick pass (opt-in, authoring budget only): triangle-ID +
 * barycentric target for 3D projection painting. Forward+ has no G-buffer, so
 * this is a CPU ray/triangle pick over meshes registered explicitly for
 * picking. It is never compiled into runtime profiles: registration returns
 * SAGE_ERR_UNSUPPORTED unless the GPU budget is AUTHORING / UNLIMITED.
 * =========================================================================*/
typedef struct SageR3dPickMesh {
    uint32_t mesh_id;
    float* positions;     /* vertex_count * 3 (owned copy) */
    uint32_t vertex_count;
    uint32_t* indices;    /* index_count (owned copy) */
    uint32_t index_count;
} SageR3dPickMesh;

static int sa_r3d_authoring_budget(const SageRender3D* r3d) {
    return r3d && (r3d->gpu_info.budget_profile == SAGE_BUDGET_AUTHORING ||
                   r3d->gpu_info.budget_profile == SAGE_BUDGET_UNLIMITED);
}

SageResult sage_r3d_pick_register_mesh(SageRender3D* r3d, uint32_t mesh_id,
                                       const float* vertices, uint32_t vertex_count,
                                       const uint32_t* indices, uint32_t index_count) {
    SageR3dPickMesh* pm;
    if (!r3d || !vertices || !indices || vertex_count == 0u || index_count < 3u)
        return SAGE_ERR_ARGUMENT;
    if (!sa_r3d_authoring_budget(r3d)) return SAGE_ERR_UNSUPPORTED;
    if (r3d->pick_mesh_count == r3d->pick_mesh_capacity) {
        uint32_t cap = r3d->pick_mesh_capacity ? r3d->pick_mesh_capacity * 2u : 8u;
        SageR3dPickMesh* nm = (SageR3dPickMesh*)sage_realloc(&r3d->allocator, r3d->pick_meshes,
                                                             (size_t)cap * sizeof(SageR3dPickMesh));
        if (!nm) return SAGE_ERR_NOMEM;
        r3d->pick_meshes = nm;
        r3d->pick_mesh_capacity = cap;
    }
    pm = &r3d->pick_meshes[r3d->pick_mesh_count];
    pm->mesh_id = mesh_id;
    pm->vertex_count = vertex_count;
    pm->index_count = index_count;
    pm->positions = (float*)sage_alloc(&r3d->allocator, (size_t)vertex_count * 3u * sizeof(float));
    pm->indices = (uint32_t*)sage_alloc(&r3d->allocator, (size_t)index_count * sizeof(uint32_t));
    if (!pm->positions || !pm->indices) {
        sage_free(&r3d->allocator, pm->positions);
        sage_free(&r3d->allocator, pm->indices);
        return SAGE_ERR_NOMEM;
    }
    memcpy(pm->positions, vertices, (size_t)vertex_count * 3u * sizeof(float));
    memcpy(pm->indices, indices, (size_t)index_count * sizeof(uint32_t));
    r3d->pick_mesh_count++;
    return SAGE_OK;
}

void sage_r3d_pick_clear(SageRender3D* r3d) {
    uint32_t i;
    if (!r3d) return;
    for (i = 0u; i < r3d->pick_mesh_count; ++i) {
        sage_free(&r3d->allocator, r3d->pick_meshes[i].positions);
        sage_free(&r3d->allocator, r3d->pick_meshes[i].indices);
    }
    r3d->pick_mesh_count = 0u;
}

/* Möller-Trumbore with barycentric output. */
static int sa_r3d_ray_tri(const float* orig, const float* dir, const float* p0,
                          const float* p1, const float* p2, float* out_t,
                          float* out_u, float* out_v) {
    float e1[3], e2[3], h[3], s[3], q[3];
    float a, f, u, v, t;
    uint32_t k;
    for (k = 0u; k < 3u; ++k) { e1[k] = p1[k] - p0[k]; e2[k] = p2[k] - p0[k]; }
    h[0] = dir[1] * e2[2] - dir[2] * e2[1];
    h[1] = dir[2] * e2[0] - dir[0] * e2[2];
    h[2] = dir[0] * e2[1] - dir[1] * e2[0];
    a = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
    if (a > -1e-9f && a < 1e-9f) return 0;
    f = 1.0f / a;
    for (k = 0u; k < 3u; ++k) s[k] = orig[k] - p0[k];
    u = f * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
    if (u < 0.0f || u > 1.0f) return 0;
    q[0] = s[1] * e1[2] - s[2] * e1[1];
    q[1] = s[2] * e1[0] - s[0] * e1[2];
    q[2] = s[0] * e1[1] - s[1] * e1[0];
    v = f * (dir[0] * q[0] + dir[1] * q[1] + dir[2] * q[2]);
    if (v < 0.0f || u + v > 1.0f) return 0;
    t = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
    if (t < 1e-6f) return 0;
    *out_t = t; *out_u = u; *out_v = v;
    return 1;
}

int sage_r3d_pick_ray(const SageRender3D* r3d, const float origin[3], const float dir[3],
                      float max_dist, SageR3dPickHit* out_hit) {
    float best = max_dist;
    int found = 0;
    uint32_t m, t;
    if (!r3d || !origin || !dir || !out_hit || !sa_r3d_authoring_budget(r3d)) return 0;
    for (m = 0u; m < r3d->pick_mesh_count; ++m) {
        const SageR3dPickMesh* pm = &r3d->pick_meshes[m];
        for (t = 0u; t + 2u < pm->index_count; t += 3u) {
            const float* p0 = &pm->positions[pm->indices[t] * 3u];
            const float* p1 = &pm->positions[pm->indices[t + 1u] * 3u];
            const float* p2 = &pm->positions[pm->indices[t + 2u] * 3u];
            float ht, hu, hv;
            if (sa_r3d_ray_tri(origin, dir, p0, p1, p2, &ht, &hu, &hv) && ht < best) {
                best = ht;
                out_hit->mesh_id = pm->mesh_id;
                out_hit->triangle_id = t / 3u;
                out_hit->barycentric[0] = 1.0f - hu - hv;
                out_hit->barycentric[1] = hu;
                out_hit->barycentric[2] = hv;
                out_hit->distance = ht;
                out_hit->point[0] = origin[0] + dir[0] * ht;
                out_hit->point[1] = origin[1] + dir[1] * ht;
                out_hit->point[2] = origin[2] + dir[2] * ht;
                found = 1;
            }
        }
    }
    return found;
}

/* =========================================================================
 * Scene Submission, Frustum Culling & Debug Draw
 * =========================================================================*/
void sage_r3d_begin_scene(SageRender3D* r3d,
                          const SageCamera3D* camera,
                          const SageSunLight3D* sun,
                          const SagePostConfig3D* post) {
    SageMat4 view, proj, lview, lproj;
    float aspect, ldir[3], leye[3], ltarget[3] = {0.0f, 0.0f, 0.0f}, lup[3] = {0.0f, 1.0f, 0.0f};
    float ext;
    if (!r3d) return;

    r3d->camera = camera ? *camera : sage_r3d_camera_default();
    r3d->sun = sun ? *sun : sage_r3d_sun_default();
    r3d->post = post ? *post : sage_r3d_post_default();
    /* M23: resolve the physical lens once per frame (focal length overrides fov;
     * zero focus distance tracks the look-at target). */
    r3d->focus_distance_m = sage_camera_focus_distance_m(&r3d->camera);
    r3d->point_light_count = 0u;
    r3d->item_count = 0u;
    r3d->inst_scratch_used = 0u;
    r3d->frame_mat_count = 0u;
    r3d->has_active_sss_desc = 0;
    r3d->debug_vert_count = 0u;
    r3d->stats.draw_calls = 0u;
    r3d->stats.instances_submitted = 0u;
    r3d->stats.instances_drawn = 0u;
    r3d->stats.instances_culled = 0u;
    r3d->stats.triangles_drawn = 0u;
    r3d->stats.debug_lines = 0u;
    r3d->decal_count = 0u;
    r3d->stats.decals_submitted = 0u;
    r3d->submit_layers = SAGE_R3D_LAYER_WORLD;

    aspect = (r3d->cfg.height > 0) ? ((float)r3d->cfg.width / (float)r3d->cfg.height) : (16.0f / 9.0f);
    sage_mat4_look_at(r3d->camera.position, r3d->camera.target, r3d->camera.up, &view);
    sage_mat4_perspective(sage_camera_fov_y_deg(&r3d->camera) * (SAGE_R3D_PI / 180.0f),
                          aspect, r3d->camera.near_plane, r3d->camera.far_plane,
                          r3d->is_vulkan, r3d->is_vulkan, &proj);
    sage_mat4_mul(&proj, &view, &r3d->view_proj);
    sage_frustum_extract(&r3d->view_proj, r3d->is_vulkan, &r3d->frustum);

    /* Orthographic sun shadow cameras: far cascade (ext) + crisp near cascade (~11 m ahead of camera) */
    ldir[0] = -r3d->sun.direction[0];
    ldir[1] = -r3d->sun.direction[1];
    ldir[2] = -r3d->sun.direction[2];
    v3_norm(ldir);
    ext = r3d->sun.shadow_extent > 1.0f ? r3d->sun.shadow_extent : 16.0f;
    ltarget[0] = r3d->camera.target[0];
    ltarget[1] = r3d->camera.target[1];
    ltarget[2] = r3d->camera.target[2];
    leye[0] = ltarget[0] + ldir[0] * (ext * 1.6f);
    leye[1] = ltarget[1] + ldir[1] * (ext * 1.6f);
    leye[2] = ltarget[2] + ldir[2] * (ext * 1.6f);
    if (fabsf(ldir[1]) > 0.98f) { lup[0] = 0.0f; lup[1] = 0.0f; lup[2] = 1.0f; }
    sage_mat4_look_at(leye, ltarget, lup, &lview);
    sage_mat4_ortho(-ext, ext, -ext, ext, 0.5f, ext * 4.0f,
                    r3d->is_vulkan, r3d->is_vulkan, &lproj);
    sage_mat4_mul(&lproj, &lview, &r3d->light_vp);
    sage_frustum_extract(&r3d->light_vp, r3d->is_vulkan, &r3d->shadow_frustum_far);

    {
        float fwd[3], nt[3], ne[3];
        float next = fminf(11.0f, ext * 0.30f);
        if (next < 4.0f) next = 4.0f;
        v3_sub(r3d->camera.target, r3d->camera.position, fwd);
        v3_norm(fwd);
        nt[0] = r3d->camera.position[0] + fwd[0] * (next * 0.65f);
        nt[1] = r3d->camera.position[1] + fwd[1] * (next * 0.35f);
        nt[2] = r3d->camera.position[2] + fwd[2] * (next * 0.65f);
        ne[0] = nt[0] + ldir[0] * (ext * 1.4f);
        ne[1] = nt[1] + ldir[1] * (ext * 1.4f);
        ne[2] = nt[2] + ldir[2] * (ext * 1.4f);
        sage_mat4_look_at(ne, nt, lup, &lview);
        sage_mat4_ortho(-next, next, -next, next, 0.5f, ext * 3.5f,
                        r3d->is_vulkan, r3d->is_vulkan, &lproj);
        sage_mat4_mul(&lproj, &lview, &r3d->light_vp_near);
        sage_frustum_extract(&r3d->light_vp_near, r3d->is_vulkan, &r3d->shadow_frustum_near);
    }
}

void sage_r3d_set_sky_colors(SageRender3D* r3d,
                             const float zenith_rgb[3],
                             const float horizon_rgb[3],
                             const float ground_rgb[3]) {
    if (!r3d) return;
    if (zenith_rgb)  memcpy(r3d->sky_zenith, zenith_rgb, sizeof(float) * 3u);
    if (horizon_rgb) memcpy(r3d->sky_horizon, horizon_rgb, sizeof(float) * 3u);
    if (ground_rgb)  memcpy(r3d->ground_color, ground_rgb, sizeof(float) * 3u);
}

void sage_r3d_set_sky(SageRender3D* r3d, const SageSky* sky) {
    if (!r3d) return;
    r3d->sky = sky;
}

void sage_r3d_set_fog_extinction(SageRender3D* r3d, const float extinction_per_m[3]) {
    if (!r3d) return;
    if (extinction_per_m) {
        r3d->fog_extinction[0] = extinction_per_m[0];
        r3d->fog_extinction[1] = extinction_per_m[1];
        r3d->fog_extinction[2] = extinction_per_m[2];
    } else {
        r3d->fog_extinction[0] = r3d->fog_extinction[1] = r3d->fog_extinction[2] = 0.0f;
    }
}

void sage_r3d_set_foliage_fade(SageRender3D* r3d, float start_m, float end_m) {
    if (!r3d) return;
    r3d->foliage_fade[0] = start_m;
    r3d->foliage_fade[1] = end_m;
}

void sage_r3d_sun_from_sky(const SageSky* sky, SageSunLight3D* out_sun) {
    const SageWeatherState* ws;
    if (!out_sun) return;
    *out_sun = sage_r3d_sun_default();
    if (!sky) return;
    ws = sage_sky_state(sky);
    if (!ws) return;

    if (ws->is_night) {
        out_sun->direction[0] = -ws->moon_dir[0];
        out_sun->direction[1] = -ws->moon_dir[1];
        out_sun->direction[2] = -ws->moon_dir[2];
        if (out_sun->direction[1] > -0.18f) out_sun->direction[1] = -0.18f;
        memcpy(out_sun->color, ws->moon_color, sizeof(float) * 3u);
        out_sun->intensity = ws->moon_intensity * 1.45f;
    } else {
        out_sun->direction[0] = -ws->sun_dir[0];
        out_sun->direction[1] = -ws->sun_dir[1];
        out_sun->direction[2] = -ws->sun_dir[2];
        if (out_sun->direction[1] > -0.14f) out_sun->direction[1] = -0.14f;
        memcpy(out_sun->color, ws->sun_color, sizeof(float) * 3u);
        out_sun->intensity = ws->sun_intensity;
    }
    out_sun->shadow_extent = 16.0f;
    out_sun->shadow_bias = 0.0025f;
    out_sun->cast_shadows = 1;
}

SageResult sage_r3d_set_cloud_map_rgba8(SageRender3D* r3d,
                                        const uint8_t* rgba,
                                        uint32_t width,
                                        uint32_t height) {
    SageGpuTextureDesc td;
    SageGpuTexture new_tex = 0u;
    if (!r3d || !rgba || width == 0u || height == 0u) return SAGE_ERR_ARGUMENT;
    if (r3d->is_ink || !r3d->has_sky_pipelines) return SAGE_OK;
    memset(&td, 0, sizeof(td));
    td.width = width;
    td.height = height;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_tex) != SAGE_OK) return SAGE_ERR_RENDER;
    if (sage_gpu_texture_upload(r3d->gpu, new_tex, rgba, (size_t)width * (size_t)height * 4u) != SAGE_OK) {
        sage_gpu_texture_destroy(r3d->gpu, new_tex);
        return SAGE_ERR_RENDER;
    }
    sage_gpu_device_wait_idle(r3d->gpu);
    sage_gpu_texture_destroy(r3d->gpu, r3d->tex_cloud_map);
    r3d->tex_cloud_map = new_tex;
    return SAGE_OK;
}

SageResult sage_r3d_set_env_map_rgba16f(SageRender3D* r3d,
                                        const uint16_t* rgba16f_pixels,
                                        uint32_t width,
                                        uint32_t height,
                                        float intensity) {
    SageGpuTextureDesc td;
    SageGpuTexture new_tex = SAGE_GPU_INVALID_HANDLE;
    SageGpuTexture new_irr = SAGE_GPU_INVALID_HANDLE;
    uint32_t mips;
    if (!r3d || !rgba16f_pixels || width == 0u || height == 0u) return SAGE_ERR_ARGUMENT;
    if (r3d->is_ink) {
        r3d->env_intensity = intensity;
        return SAGE_OK;
    }
    mips = compute_mip_levels(width, height);
    memset(&td, 0, sizeof(td));
    td.width = width;
    td.height = height;
    td.mip_levels = mips;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST | SAGE_GPU_TEXTURE_TRANSFER_SRC;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_tex) != SAGE_OK) return SAGE_ERR_RENDER;
    if (sage_gpu_texture_upload(r3d->gpu, new_tex, rgba16f_pixels,
                                (size_t)width * (size_t)height * 8u) != SAGE_OK) {
        sage_gpu_texture_destroy(r3d->gpu, new_tex);
        return SAGE_ERR_RENDER;
    }

    /* Also convolve a lightweight 32x16 diffuse irradiance map from the raw equirectangular HDRI */
    {
        const uint32_t irr_w = 32u, irr_h = 16u;
        const size_t src_px = (size_t)width * (size_t)height;
        float* src_f32 = (float*)sage_alloc(&r3d->allocator, src_px * 4u * sizeof(float));
        uint16_t* irr_f16 = (uint16_t*)sage_alloc(&r3d->allocator, (size_t)irr_w * irr_h * 4u * sizeof(uint16_t));
        if (src_f32 && irr_f16) {
            size_t k;
            for (k = 0u; k < src_px * 4u; ++k) {
                src_f32[k] = sage_f16_to_f32(rgba16f_pixels[k]);
            }
            if (sage_ibl_convolve_equirect_f32(src_f32, width, height,
                                               irr_w, irr_h, 24u, irr_f16,
                                               0u, 0u, 0u, 0u, NULL) == SAGE_OK) {
                memset(&td, 0, sizeof(td));
                td.width = irr_w;
                td.height = irr_h;
                td.mip_levels = 1u;
                td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
                td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
                if (sage_gpu_texture_create(r3d->gpu, &td, &new_irr) == SAGE_OK) {
                    if (sage_gpu_texture_upload(r3d->gpu, new_irr, irr_f16,
                                                (size_t)irr_w * irr_h * 8u) != SAGE_OK) {
                        sage_gpu_texture_destroy(r3d->gpu, new_irr);
                        new_irr = SAGE_GPU_INVALID_HANDLE;
                    }
                }
            }
        }
        sage_free(&r3d->allocator, src_f32);
        sage_free(&r3d->allocator, irr_f16);
    }

    sage_gpu_device_wait_idle(r3d->gpu);
    if (r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE) {
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_hdr);
    }
    if (new_irr != SAGE_GPU_INVALID_HANDLE) {
        if (r3d->tex_env_irr != SAGE_GPU_INVALID_HANDLE) {
            sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_irr);
        }
        r3d->tex_env_irr = new_irr;
        r3d->has_env_irr = 1;
    }
    r3d->tex_env_hdr = new_tex;
    r3d->env_intensity = intensity > 0.0f ? intensity : 1.0f;
    r3d->env_max_mip = (float)(mips > 1u ? mips - 1u : 1u);
    return SAGE_OK;
}

SageResult sage_r3d_set_ibl(SageRender3D* r3d,
                            const SageIblAssetView* ibl_view,
                            float intensity) {
    SageGpuTextureDesc td;
    SageGpuTexture new_irr = SAGE_GPU_INVALID_HANDLE;
    SageGpuTexture new_rad = SAGE_GPU_INVALID_HANDLE;
    uint32_t m;
    if (!r3d || !ibl_view || !ibl_view->irr_rgba16f || !ibl_view->physical_base ||
        ibl_view->irr_width == 0u || ibl_view->irr_height == 0u ||
        ibl_view->rad_width == 0u || ibl_view->rad_height == 0u ||
        ibl_view->rad_mip_count == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    if (r3d->is_ink) {
        r3d->env_intensity = intensity > 0.0f ? intensity : 1.0f;
        r3d->has_env_irr = 1;
        return SAGE_OK;
    }

    /* 1. Upload convolved diffuse irradiance map (RGBA16F, 1 mip) */
    memset(&td, 0, sizeof(td));
    td.width = ibl_view->irr_width;
    td.height = ibl_view->irr_height;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_irr) != SAGE_OK ||
        sage_gpu_texture_upload(r3d->gpu, new_irr, ibl_view->irr_rgba16f, ibl_view->irr_bytes) != SAGE_OK) {
        if (new_irr != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, new_irr);
        return SAGE_ERR_RENDER;
    }

    /* 2. Upload prefiltered GGX specular radiance mip chain (RGBA16F, per-mip upload) */
    memset(&td, 0, sizeof(td));
    td.width = ibl_view->rad_width;
    td.height = ibl_view->rad_height;
    td.mip_levels = ibl_view->rad_mip_count;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_rad) != SAGE_OK) {
        sage_gpu_texture_destroy(r3d->gpu, new_irr);
        return SAGE_ERR_RENDER;
    }
    for (m = 0u; m < ibl_view->rad_mip_count; ++m) {
        const SageIblMipDesc* md = &ibl_view->rad_mips[m];
        if ((size_t)md->data_offset + (size_t)md->data_size > ibl_view->physical_size) {
            sage_gpu_texture_destroy(r3d->gpu, new_irr);
            sage_gpu_texture_destroy(r3d->gpu, new_rad);
            return SAGE_ERR_ARGUMENT;
        }
        if (sage_gpu_texture_upload_mip(r3d->gpu, new_rad, m,
                                        ibl_view->physical_base + md->data_offset,
                                        md->data_size) != SAGE_OK) {
            sage_gpu_texture_destroy(r3d->gpu, new_irr);
            sage_gpu_texture_destroy(r3d->gpu, new_rad);
            return SAGE_ERR_RENDER;
        }
    }

    sage_gpu_device_wait_idle(r3d->gpu);
    if (r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_hdr);
    if (r3d->tex_env_irr != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, r3d->tex_env_irr);
    r3d->tex_env_hdr = new_rad;
    r3d->tex_env_irr = new_irr;
    r3d->has_env_irr = 1;
    r3d->env_intensity = intensity > 0.0f ? intensity : 1.0f;
    r3d->env_max_mip = (float)(ibl_view->rad_mip_count > 1u ? ibl_view->rad_mip_count - 1u : 1u);
    return SAGE_OK;
}

static float r3d_probe_f16_sanitize(float v) {
    if (!(v == v)) return 0.0f;
    if (v > 65504.0f) return 65504.0f;
    if (v < -65504.0f) return -65504.0f;
    return v;
}

/* M25 pass accounting: every render pass sage_r3d_render() begins goes through here. */
static SageResult r3d_begin_pass(SageRender3D* r3d, const SageGpuRenderPassBegin* rpb) {
    SageResult res = sage_gpu_cmd_begin_render_pass(r3d->gpu, rpb);
    if (res == SAGE_OK) r3d->stats.render_passes++;
    return res;
}

static SageResult r3d_bind_probe_textures(SageRender3D* r3d) {
    SageGpuTexture sh = r3d->tex_probe_sh != SAGE_GPU_INVALID_HANDLE
                            ? r3d->tex_probe_sh : r3d->tex_white;
    SageGpuTexture depth = r3d->tex_probe_depth != SAGE_GPU_INVALID_HANDLE
                               ? r3d->tex_probe_depth : r3d->tex_white;
    SageGpuTexture refl = r3d->tex_refl_rad != SAGE_GPU_INVALID_HANDLE
                              ? r3d->tex_refl_rad
                              : (r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE
                                     ? r3d->tex_env_hdr : r3d->tex_env_fallback);
    if (sage_gpu_cmd_bind_texture(r3d->gpu, 12u, sh, r3d->samp_linear) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r3d->gpu, 13u, depth, r3d->samp_linear) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r3d->gpu, 14u, refl, r3d->samp_linear) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    /* M25: decal data (texelFetch, nearest) and atlas (trilinear, explicit gradients),
     * bound with every PBR pipeline that binds the probe textures. */
    if (sage_gpu_cmd_bind_texture(r3d->gpu, 15u,
                                  r3d->tex_decal_data != SAGE_GPU_INVALID_HANDLE ? r3d->tex_decal_data : r3d->tex_white,
                                  r3d->samp_shadow) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r3d->gpu, 16u,
                                  r3d->tex_decal_atlas != SAGE_GPU_INVALID_HANDLE ? r3d->tex_decal_atlas : r3d->tex_white,
                                  r3d->samp_linear) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

/* =========================================================================
 * M25 Projected PBR Decals
 *
 * Per frame, visible decals are binned on the CPU into a view-space cluster
 * grid (16 x 9 screen tiles x 24 logarithmic depth slices) and written into
 * one RGBA32F data texture that the forward PBR shader reads with texelFetch:
 *
 *   [0, n*8)              decal records, 8 texels each:
 *                           0..2  world -> unit-box rows (local in [-0.5, 0.5]^3)
 *                           3     atlas rect (u0, v0, du, dv) in the albedo page
 *                           4     tint rgb, opacity
 *                           5     roughness, metallic, normal strength, flags
 *                                 (channels bits 0..4, normal page 5, ORM page 6,
 *                                  textured 7, layer mask bits 8..15)
 *                           6     cos(fade start), cos(fade end), edge fade, 0
 *                           7     reserved
 *   [hdr, hdr + clusters) cluster headers (offset, count)
 *   [list, ...)           packed decal indices, 4 per texel
 *
 * Each cluster list is stored highest priority first; the shader walks it
 * backwards so higher priorities blend last. Overflowing clusters keep their
 * SAGE_R3D_DECALS_PER_CLUSTER highest-priority decals.
 * =========================================================================*/
#define R3D_DECAL_TEXELS 8u
#define R3D_DECAL_DATA_WIDTH 1024u
#define R3D_DECAL_GUTTER 16u
#define R3D_DECAL_CLUSTERS (SAGE_R3D_DECAL_CLUSTERS_X * SAGE_R3D_DECAL_CLUSTERS_Y * SAGE_R3D_DECAL_CLUSTERS_Z)
#define R3D_DECAL_FLAG_HAS_NORMAL 32u
#define R3D_DECAL_FLAG_HAS_ORM 64u
#define R3D_DECAL_FLAG_TEXTURED 128u

SageR3dDecal sage_r3d_decal_default(void) {
    SageR3dDecal d;
    memset(&d, 0, sizeof(d));
    d.rotation_xyzw[3] = 1.0f;
    d.size[0] = d.size[1] = d.size[2] = 1.0f;
    d.tint[0] = d.tint[1] = d.tint[2] = 1.0f;
    d.opacity = 1.0f;
    d.roughness = 0.8f;
    d.metallic = 0.0f;
    d.normal_strength = 1.0f;
    d.channels = SAGE_R3D_DECAL_ALL_CHANNELS;
    d.angle_fade_start_deg = 60.0f;
    d.angle_fade_end_deg = 80.0f;
    d.edge_fade = 0.25f;
    d.priority = 0;
    d.layer_mask = SAGE_R3D_LAYER_WORLD | SAGE_R3D_LAYER_DYNAMIC;
    return d;
}

void sage_r3d_set_submit_layers(SageRender3D* r3d, uint32_t layers) {
    if (!r3d) return;
    r3d->submit_layers = layers & 0xFFu;
}

static void r3d_decal_atlas_reset_pages(SageRender3D* r3d) {
    const size_t page_px = (size_t)SAGE_R3D_DECAL_ATLAS_PAGE * (size_t)SAGE_R3D_DECAL_ATLAS_PAGE;
    uint8_t* p = r3d->decal_atlas;
    size_t i;
    memset(p, 0, page_px * 4u); /* Albedo page: transparent */
    for (i = 0u; i < page_px; ++i) { /* Normal page: flat +Z */
        uint8_t* q = p + (page_px + i) * 4u;
        q[0] = 128u; q[1] = 128u; q[2] = 255u; q[3] = 255u;
    }
    memset(p + page_px * 8u, 255, page_px * 4u); /* ORM page: AO 1, rough 1, metal 1 */
}

static void r3d_decal_blit_page(uint8_t* atlas, uint32_t page, uint32_t x, uint32_t y,
                                uint32_t w, uint32_t h, const uint8_t* src) {
    const uint32_t A = SAGE_R3D_DECAL_ATLAS_PAGE;
    const uint32_t G = R3D_DECAL_GUTTER;
    uint32_t dy, dx;
    /* The image plus a G-pixel replicated border so filtered mips never read a neighbour. */
    for (dy = 0u; dy < h + 2u * G; ++dy) {
        int32_t sy = (int32_t)dy - (int32_t)G;
        uint32_t ay = y - G + dy;
        if (sy < 0) sy = 0;
        if (sy >= (int32_t)h) sy = (int32_t)h - 1;
        if (ay >= A) continue;
        for (dx = 0u; dx < w + 2u * G; ++dx) {
            int32_t sx = (int32_t)dx - (int32_t)G;
            uint32_t ax = x - G + dx;
            const uint8_t* s;
            uint8_t* d;
            if (sx < 0) sx = 0;
            if (sx >= (int32_t)w) sx = (int32_t)w - 1;
            if (ax >= A) continue;
            s = src + ((size_t)sy * w + (size_t)sx) * 4u;
            d = atlas + (((size_t)page * A + ay) * A + ax) * 4u;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
        }
    }
}

SageResult sage_r3d_decal_image_create_rgba8(SageRender3D* r3d,
                                             uint32_t width,
                                             uint32_t height,
                                             const uint8_t* albedo_rgba8,
                                             const uint8_t* normal_rgba8,
                                             const uint8_t* orm_rgba8,
                                             SageR3dDecalImage* out_image) {
    const uint32_t A = SAGE_R3D_DECAL_ATLAS_PAGE;
    const uint32_t G = R3D_DECAL_GUTTER;
    uint32_t pw, ph, x, y, idx;
    if (!r3d || width == 0u || height == 0u || !albedo_rgba8 || !out_image) return SAGE_ERR_ARGUMENT;
    if (r3d->decal_image_count >= SAGE_R3D_MAX_DECAL_IMAGES) return SAGE_ERR_LIMIT;
    pw = ((width + 15u) & ~15u) + 2u * G;
    ph = ((height + 15u) & ~15u) + 2u * G;
    if (pw > A || ph > A) return SAGE_ERR_LIMIT;
    if (r3d->atlas_shelf_x + pw > A) {
        r3d->atlas_shelf_y += r3d->atlas_shelf_h;
        r3d->atlas_shelf_x = 0u;
        r3d->atlas_shelf_h = 0u;
    }
    if (r3d->atlas_shelf_y + ph > A) return SAGE_ERR_LIMIT;
    if (!r3d->decal_atlas) {
        r3d->decal_atlas = (uint8_t*)sage_alloc(&r3d->allocator, (size_t)A * (size_t)A * 3u * 4u);
        if (!r3d->decal_atlas) return SAGE_ERR_NOMEM;
        r3d_decal_atlas_reset_pages(r3d);
    }
    x = r3d->atlas_shelf_x + G;
    y = r3d->atlas_shelf_y + G;
    r3d_decal_blit_page(r3d->decal_atlas, 0u, x, y, width, height, albedo_rgba8);
    if (normal_rgba8) r3d_decal_blit_page(r3d->decal_atlas, 1u, x, y, width, height, normal_rgba8);
    if (orm_rgba8) r3d_decal_blit_page(r3d->decal_atlas, 2u, x, y, width, height, orm_rgba8);
    r3d->atlas_shelf_x += pw;
    if (ph > r3d->atlas_shelf_h) r3d->atlas_shelf_h = ph;

    idx = r3d->decal_image_count++;
    r3d->decal_image_rect[idx][0] = (float)x / (float)A;
    r3d->decal_image_rect[idx][1] = (float)y / (float)(3u * A);
    r3d->decal_image_rect[idx][2] = (float)width / (float)A;
    r3d->decal_image_rect[idx][3] = (float)height / (float)(3u * A);
    r3d->decal_image_pages[idx] = (uint8_t)((normal_rgba8 ? 1u : 0u) | (orm_rgba8 ? 2u : 0u));
    r3d->decal_atlas_dirty = 1;
    *out_image = idx + 1u;
    return SAGE_OK;
}

static SageResult r3d_decal_asset_rgba8(const SageTextureAssetView* v, uint32_t w, uint32_t h,
                                        const uint8_t** out) {
    size_t sz = 0u;
    *out = NULL;
    if (!v) return SAGE_OK;
    if (v->mip_count == 0u || v->mips[0].width != w || v->mips[0].height != h) return SAGE_ERR_ARGUMENT;
    /* Only the uncompressed variant can be repacked into the atlas: an ASTC/BCn-only
     * SAGETEX1 has no RGBA8 mip and is rejected as unsupported. */
    if (v->rgba_format != SAGE_GPU_FORMAT_RGBA8_UNORM ||
        sage_asset_texture_get_mip(v, 0u, SAGE_GPU_FORMAT_RGBA8_UNORM, out, &sz) != SAGE_OK ||
        sz < (size_t)w * (size_t)h * 4u) {
        *out = NULL;
        return SAGE_ERR_UNSUPPORTED;
    }
    return SAGE_OK;
}

SageResult sage_r3d_decal_image_create_from_assets(SageRender3D* r3d,
                                                   const SageTextureAssetView* albedo,
                                                   const SageTextureAssetView* normal,
                                                   const SageTextureAssetView* orm,
                                                   SageR3dDecalImage* out_image) {
    const uint8_t *a = NULL, *n = NULL, *o = NULL;
    uint32_t w, h;
    SageResult res;
    if (!r3d || !albedo || !out_image || albedo->mip_count == 0u) return SAGE_ERR_ARGUMENT;
    w = albedo->mips[0].width;
    h = albedo->mips[0].height;
    if ((res = r3d_decal_asset_rgba8(albedo, w, h, &a)) != SAGE_OK) return res;
    if ((res = r3d_decal_asset_rgba8(normal, w, h, &n)) != SAGE_OK) return res;
    if ((res = r3d_decal_asset_rgba8(orm, w, h, &o)) != SAGE_OK) return res;
    return sage_r3d_decal_image_create_rgba8(r3d, w, h, a, n, o, out_image);
}

void sage_r3d_decal_images_clear(SageRender3D* r3d) {
    if (!r3d) return;
    r3d->decal_image_count = 0u;
    r3d->atlas_shelf_x = r3d->atlas_shelf_y = r3d->atlas_shelf_h = 0u;
    if (r3d->decal_atlas) {
        r3d_decal_atlas_reset_pages(r3d);
        r3d->decal_atlas_dirty = 1;
    }
}

SageResult sage_r3d_decal_apply_material(const SageMaterialDesc* material, SageR3dDecal* io_decal) {
    SageMaterialDesc m;
    if (!material || !io_decal || (material->shading_flags & SAGE_MAT_FLAG_DECAL) == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    m = *material;
    sage_material_sanitize(&m);
    io_decal->tint[0] = m.base_color[0] * m.base_weight;
    io_decal->tint[1] = m.base_color[1] * m.base_weight;
    io_decal->tint[2] = m.base_color[2] * m.base_weight;
    io_decal->opacity = m.opacity;
    io_decal->roughness = m.roughness;
    io_decal->metallic = m.metallic;
    io_decal->normal_strength = m.normal_scale < 0.0f ? 0.0f : (m.normal_scale > 1.0f ? 1.0f : m.normal_scale);
    return SAGE_OK;
}

static int r3d_finite3(const float v[3]) {
    return v[0] == v[0] && v[1] == v[1] && v[2] == v[2] &&
           fabsf(v[0]) < 1e30f && fabsf(v[1]) < 1e30f && fabsf(v[2]) < 1e30f;
}

SageResult sage_r3d_submit_decal(SageRender3D* r3d, const SageR3dDecal* decal) {
    if (!r3d || !decal) return SAGE_ERR_ARGUMENT;
    if (!r3d_finite3(decal->position) || !r3d_finite3(decal->size) ||
        !(decal->size[0] > 0.0f) || !(decal->size[1] > 0.0f) || !(decal->size[2] > 0.0f) ||
        decal->image > r3d->decal_image_count) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!r3d->decals) {
        r3d->decals = (SageR3dDecal*)sage_alloc(&r3d->allocator, SAGE_R3D_MAX_DECALS * sizeof(SageR3dDecal));
        if (!r3d->decals) return SAGE_ERR_NOMEM;
    }
    if (r3d->decal_count >= SAGE_R3D_MAX_DECALS) return SAGE_ERR_LIMIT;
    r3d->decals[r3d->decal_count++] = *decal;
    r3d->stats.decals_submitted++;
    return SAGE_OK;
}

static void r3d_mat4_xform(const SageMat4* m, const float p[3], float out[4]) {
    int r;
    for (r = 0; r < 4; ++r) {
        out[r] = m->m[r] * p[0] + m->m[4 + r] * p[1] + m->m[8 + r] * p[2] + m->m[12 + r];
    }
}

static int32_t r3d_clampi(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float r3d_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static int r3d_decal_before(const SageR3dDecal* decals, uint32_t a, uint32_t b) {
    if (decals[a].priority != decals[b].priority) return decals[a].priority < decals[b].priority;
    return a < b;
}

/* Grows the CPU data buffers and GPU data texture to `rows` (rounded up to 8). */
static SageResult r3d_decal_ensure_rows(SageRender3D* r3d, uint32_t rows, int* recreated) {
    size_t floats;
    float* nd;
    float* np;
    *recreated = 0;
    if (rows <= r3d->decal_data_rows && r3d->decal_data) return SAGE_OK;
    rows = (rows + 7u) & ~7u;
    floats = (size_t)rows * R3D_DECAL_DATA_WIDTH * 4u;
    nd = (float*)sage_alloc(&r3d->allocator, floats * sizeof(float));
    np = (float*)sage_alloc(&r3d->allocator, floats * sizeof(float));
    if (!nd || !np) {
        sage_free(&r3d->allocator, nd);
        sage_free(&r3d->allocator, np);
        return SAGE_ERR_NOMEM;
    }
    memset(nd, 0, floats * sizeof(float));
    memset(np, 0, floats * sizeof(float));
    sage_free(&r3d->allocator, r3d->decal_data);
    sage_free(&r3d->allocator, r3d->decal_data_prev);
    r3d->decal_data = nd;
    r3d->decal_data_prev = np;
    r3d->decal_data_rows = rows;
    r3d->decal_data_prev_texels = 0u;
    if (r3d->tex_decal_data != SAGE_GPU_INVALID_HANDLE) {
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_decal_data);
        r3d->tex_decal_data = SAGE_GPU_INVALID_HANDLE;
    }
    {
        SageGpuTextureDesc td;
        memset(&td, 0, sizeof(td));
        td.width = R3D_DECAL_DATA_WIDTH;
        td.height = rows;
        td.mip_levels = 1u;
        td.format = SAGE_GPU_FORMAT_RGBA32_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
        if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_decal_data) != SAGE_OK) {
            r3d->tex_decal_data = SAGE_GPU_INVALID_HANDLE;
            return SAGE_ERR_RENDER;
        }
    }
    *recreated = 1;
    return SAGE_OK;
}

static SageResult r3d_decal_upload_atlas(SageRender3D* r3d) {
    const uint32_t A = SAGE_R3D_DECAL_ATLAS_PAGE;
    size_t bytes = (size_t)A * (size_t)A * 3u * 4u;
    if (!r3d->decal_atlas || !r3d->decal_atlas_dirty) return SAGE_OK;
    if (r3d->tex_decal_atlas == SAGE_GPU_INVALID_HANDLE) {
        SageGpuTextureDesc td;
        memset(&td, 0, sizeof(td));
        td.width = A;
        td.height = 3u * A;
        td.mip_levels = compute_mip_levels(A, 3u * A);
        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST | SAGE_GPU_TEXTURE_TRANSFER_SRC;
        if (sage_gpu_texture_create(r3d->gpu, &td, &r3d->tex_decal_atlas) != SAGE_OK) {
            r3d->tex_decal_atlas = SAGE_GPU_INVALID_HANDLE;
            return SAGE_ERR_RENDER;
        }
    }
    /* Whole re-upload; the backend builds the box-filtered mip chain (16-pixel
     * aligned images and gutters keep mips 1..4 from bleeding across images). */
    if (sage_gpu_texture_upload(r3d->gpu, r3d->tex_decal_atlas, r3d->decal_atlas, bytes) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    r3d->decal_atlas_dirty = 0;
    r3d->stats.decal_upload_bytes += (uint64_t)bytes;
    return SAGE_OK;
}

/* Culls, sorts and bins this frame's decals, uploads the data texture when it
 * changed, and fills the frame UBO decal fields. Runs before any pass is
 * recorded, so it adds no render pass. */
static SageResult r3d_decal_prepare(SageRender3D* r3d, SageR3DFrameUbo* fubo) {
    const uint32_t CX = SAGE_R3D_DECAL_CLUSTERS_X;
    const uint32_t CY = SAGE_R3D_DECAL_CLUSTERS_Y;
    const uint32_t CZ = SAGE_R3D_DECAL_CLUSTERS_Z;
    const uint32_t NC = R3D_DECAL_CLUSTERS;
    const uint32_t W = R3D_DECAL_DATA_WIDTH;
    uint32_t n = r3d->decal_count;
    uint32_t nvis = 0u, total = 0u, i, k, c;
    uint32_t *order, *perm, *counts, *cursor;
    float nearp, farp, lnn, slice_scale, mx, my;
    uint32_t hdr_base, list_base, texels, rows;
    int recreated = 0;
    float* data;

    r3d->stats.decals_visible = 0u;
    r3d->stats.decal_cluster_entries = 0u;
    r3d->stats.decal_clusters_overflowed = 0u;
    r3d->stats.decal_max_per_cluster = 0u;
    r3d->stats.decal_upload_bytes = 0u;
    if (r3d->is_ink || r3d->q_active.decals == (uint32_t)SAGE_R3D_DECALS_OFF || n == 0u) return SAGE_OK;
    if (r3d_decal_upload_atlas(r3d) != SAGE_OK) return SAGE_ERR_RENDER;

    if (!r3d->decal_scratch) {
        r3d->decal_scratch = (uint32_t*)sage_alloc(&r3d->allocator,
                                                   (2u * SAGE_R3D_MAX_DECALS + 2u * NC) * sizeof(uint32_t));
        r3d->decal_ranges = (int32_t*)sage_alloc(&r3d->allocator, SAGE_R3D_MAX_DECALS * 6u * sizeof(int32_t));
        if (!r3d->decal_scratch || !r3d->decal_ranges) return SAGE_ERR_NOMEM;
    }
    order = r3d->decal_scratch;
    perm = order + SAGE_R3D_MAX_DECALS;
    counts = perm + SAGE_R3D_MAX_DECALS;
    cursor = counts + NC;

    nearp = r3d->camera.near_plane > 1e-4f ? r3d->camera.near_plane : 0.1f;
    farp = r3d->camera.far_plane > nearp * 2.0f ? r3d->camera.far_plane : nearp * 2.0f;
    lnn = logf(nearp);
    slice_scale = (float)CZ / logf(farp / nearp);
    /* One-pixel margin in NDC covers the TAA sub-pixel jitter. */
    mx = 2.0f / (float)(r3d->render_w > 0 ? r3d->render_w : 960);
    my = 2.0f / (float)(r3d->render_h > 0 ? r3d->render_h : 540);

    /* 1. Cull against the camera frustum and project each box to a cluster range. */
    for (i = 0u; i < n; ++i) {
        const SageR3dDecal* d = &r3d->decals[i];
        float q[4], ql, ax[3][3], h[3], mn[3], mxw[3];
        float wmin = 1e30f, wmax = -1e30f, x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        int crosses = 0, cidx, j;
        int32_t* r;
        static const float unit[3][3] = { {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f} };
        ql = sqrtf(d->rotation_xyzw[0] * d->rotation_xyzw[0] + d->rotation_xyzw[1] * d->rotation_xyzw[1] +
                   d->rotation_xyzw[2] * d->rotation_xyzw[2] + d->rotation_xyzw[3] * d->rotation_xyzw[3]);
        if (!(ql > 1e-8f)) { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; ql = 1.0f; }
        else { q[0] = d->rotation_xyzw[0] / ql; q[1] = d->rotation_xyzw[1] / ql; q[2] = d->rotation_xyzw[2] / ql; q[3] = d->rotation_xyzw[3] / ql; }
        for (j = 0; j < 3; ++j) {
            quat_rot_v3(q, unit[j], ax[j]);
            h[j] = 0.5f * d->size[j];
        }
        for (j = 0; j < 3; ++j) {
            float e = fabsf(ax[0][j]) * h[0] + fabsf(ax[1][j]) * h[1] + fabsf(ax[2][j]) * h[2];
            mn[j] = d->position[j] - e;
            mxw[j] = d->position[j] + e;
        }
        if (!sage_frustum_intersects_aabb(&r3d->frustum, mn, mxw)) continue;
        for (cidx = 0; cidx < 8; ++cidx) {
            float p[3], clip[4];
            float sx = (cidx & 1) ? 1.0f : -1.0f;
            float sy = (cidx & 2) ? 1.0f : -1.0f;
            float sz = (cidx & 4) ? 1.0f : -1.0f;
            for (j = 0; j < 3; ++j) {
                p[j] = d->position[j] + sx * h[0] * ax[0][j] + sy * h[1] * ax[1][j] + sz * h[2] * ax[2][j];
            }
            r3d_mat4_xform(&r3d->view_proj, p, clip);
            if (clip[3] < wmin) wmin = clip[3];
            if (clip[3] > wmax) wmax = clip[3];
            if (clip[3] < nearp * 0.999f) {
                crosses = 1;
            } else {
                float nx = clip[0] / clip[3], ny = clip[1] / clip[3];
                if (nx < x0) x0 = nx;
                if (nx > x1) x1 = nx;
                if (ny < y0) y0 = ny;
                if (ny > y1) y1 = ny;
            }
        }
        if (wmax < nearp) continue;
        r = &r3d->decal_ranges[nvis * 6u];
        if (crosses) {
            r[0] = 0; r[1] = (int32_t)CX - 1;
            r[2] = 0; r[3] = (int32_t)CY - 1;
            wmin = nearp;
        } else {
            if (x1 < -1.0f || x0 > 1.0f || y1 < -1.0f || y0 > 1.0f) continue;
            r[0] = r3d_clampi((int32_t)floorf(((x0 - mx) * 0.5f + 0.5f) * (float)CX), 0, (int32_t)CX - 1);
            r[1] = r3d_clampi((int32_t)floorf(((x1 + mx) * 0.5f + 0.5f) * (float)CX), 0, (int32_t)CX - 1);
            r[2] = r3d_clampi((int32_t)floorf(((y0 - my) * 0.5f + 0.5f) * (float)CY), 0, (int32_t)CY - 1);
            r[3] = r3d_clampi((int32_t)floorf(((y1 + my) * 0.5f + 0.5f) * (float)CY), 0, (int32_t)CY - 1);
        }
        r[4] = r3d_clampi((int32_t)floorf((logf(fmaxf(wmin * 0.995f, nearp)) - lnn) * slice_scale), 0, (int32_t)CZ - 1);
        r[5] = r3d_clampi((int32_t)floorf((logf(fmaxf(wmax * 1.005f, nearp)) - lnn) * slice_scale), 0, (int32_t)CZ - 1);
        order[nvis] = i;
        perm[nvis] = nvis;
        nvis++;
    }
    r3d->stats.decals_visible = nvis;
    if (nvis == 0u) return SAGE_OK;

    /* 2. Ascending (priority, submission id): insertion sort is linear for the
     * common already-ordered case. */
    for (k = 1u; k < nvis; ++k) {
        uint32_t key = perm[k];
        uint32_t m = k;
        while (m > 0u && r3d_decal_before(r3d->decals, order[key], order[perm[m - 1u]])) {
            perm[m] = perm[m - 1u];
            m--;
        }
        perm[m] = key;
    }

    /* 3. Count per cluster (highest priority first), cap, prefix sum. */
    memset(counts, 0, NC * sizeof(uint32_t));
    for (k = nvis; k-- > 0u;) {
        const int32_t* r = &r3d->decal_ranges[perm[k] * 6u];
        int32_t x, y, z;
        for (z = r[4]; z <= r[5]; ++z)
            for (y = r[2]; y <= r[3]; ++y)
                for (x = r[0]; x <= r[1]; ++x)
                    counts[((uint32_t)z * CY + (uint32_t)y) * CX + (uint32_t)x]++;
    }
    for (c = 0u; c < NC; ++c) {
        uint32_t cnt = counts[c];
        if (cnt > SAGE_R3D_DECALS_PER_CLUSTER) {
            cnt = SAGE_R3D_DECALS_PER_CLUSTER;
            r3d->stats.decal_clusters_overflowed++;
        }
        if (cnt > r3d->stats.decal_max_per_cluster) r3d->stats.decal_max_per_cluster = cnt;
        counts[c] = cnt;
        cursor[c] = total;
        total += cnt;
    }
    r3d->stats.decal_cluster_entries = total;

    /* 4. Pack records, headers and lists into the data texture. */
    hdr_base = nvis * R3D_DECAL_TEXELS;
    list_base = hdr_base + NC;
    texels = list_base + (total + 3u) / 4u;
    rows = (texels + W - 1u) / W;
    if (r3d_decal_ensure_rows(r3d, rows, &recreated) != SAGE_OK) return SAGE_ERR_RENDER;
    data = r3d->decal_data;
    memset(data, 0, (size_t)texels * 4u * sizeof(float));
    for (k = 0u; k < nvis; ++k) {
        const SageR3dDecal* d = &r3d->decals[order[k]];
        float* t = data + (size_t)k * R3D_DECAL_TEXELS * 4u;
        float q[4], ql, ax[3][3];
        float ca, cb;
        uint32_t flags = d->channels & SAGE_R3D_DECAL_ALL_CHANNELS;
        int j;
        static const float unit[3][3] = { {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f} };
        ql = sqrtf(d->rotation_xyzw[0] * d->rotation_xyzw[0] + d->rotation_xyzw[1] * d->rotation_xyzw[1] +
                   d->rotation_xyzw[2] * d->rotation_xyzw[2] + d->rotation_xyzw[3] * d->rotation_xyzw[3]);
        if (!(ql > 1e-8f)) { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; }
        else { q[0] = d->rotation_xyzw[0] / ql; q[1] = d->rotation_xyzw[1] / ql; q[2] = d->rotation_xyzw[2] / ql; q[3] = d->rotation_xyzw[3] / ql; }
        for (j = 0; j < 3; ++j) {
            quat_rot_v3(q, unit[j], ax[j]);
            t[j * 4 + 0] = ax[j][0] / d->size[j];
            t[j * 4 + 1] = ax[j][1] / d->size[j];
            t[j * 4 + 2] = ax[j][2] / d->size[j];
            t[j * 4 + 3] = -(ax[j][0] * d->position[0] + ax[j][1] * d->position[1] + ax[j][2] * d->position[2]) / d->size[j];
        }
        if (d->image > 0u && d->image <= r3d->decal_image_count && r3d->tex_decal_atlas != SAGE_GPU_INVALID_HANDLE) {
            uint32_t im = d->image - 1u;
            t[12] = r3d->decal_image_rect[im][0];
            t[13] = r3d->decal_image_rect[im][1];
            t[14] = r3d->decal_image_rect[im][2];
            t[15] = r3d->decal_image_rect[im][3];
            flags |= R3D_DECAL_FLAG_TEXTURED;
            if (r3d->decal_image_pages[im] & 1u) flags |= R3D_DECAL_FLAG_HAS_NORMAL;
            if (r3d->decal_image_pages[im] & 2u) flags |= R3D_DECAL_FLAG_HAS_ORM;
        }
        t[16] = fmaxf(d->tint[0], 0.0f);
        t[17] = fmaxf(d->tint[1], 0.0f);
        t[18] = fmaxf(d->tint[2], 0.0f);
        t[19] = r3d_clampf(d->opacity, 0.0f, 1.0f);
        t[20] = r3d_clampf(d->roughness, 0.04f, 1.0f);
        t[21] = r3d_clampf(d->metallic, 0.0f, 1.0f);
        t[22] = r3d_clampf(d->normal_strength, 0.0f, 1.0f);
        t[23] = (float)(flags | ((d->layer_mask & 0xFFu) << 8u));
        ca = r3d_clampf(d->angle_fade_start_deg, 0.0f, 180.0f);
        cb = r3d_clampf(d->angle_fade_end_deg, ca, 180.0f);
        t[24] = cosf(ca * (SAGE_R3D_PI / 180.0f));
        t[25] = cosf(cb * (SAGE_R3D_PI / 180.0f));
        t[26] = r3d_clampf(d->edge_fade, 0.0f, 1.0f);
        t[27] = 0.0f;
    }
    for (c = 0u; c < NC; ++c) {
        float* hd = data + (size_t)(hdr_base + c) * 4u;
        hd[0] = (float)cursor[c];
        hd[1] = (float)counts[c];
    }
    for (k = nvis; k-- > 0u;) {
        uint32_t v = perm[k];
        const int32_t* r = &r3d->decal_ranges[v * 6u];
        int32_t x, y, z;
        for (z = r[4]; z <= r[5]; ++z) {
            for (y = r[2]; y <= r[3]; ++y) {
                for (x = r[0]; x <= r[1]; ++x) {
                    uint32_t cl = ((uint32_t)z * CY + (uint32_t)y) * CX + (uint32_t)x;
                    uint32_t off = (uint32_t)data[(size_t)(hdr_base + cl) * 4u];
                    if (cursor[cl] < off + counts[cl]) {
                        uint32_t e = cursor[cl]++;
                        data[(size_t)(list_base + e / 4u) * 4u + (e & 3u)] = (float)v;
                    }
                }
            }
        }
    }

    /* 5. Upload only when the packed contents changed. */
    if (recreated || texels != r3d->decal_data_prev_texels ||
        memcmp(data, r3d->decal_data_prev, (size_t)texels * 4u * sizeof(float)) != 0) {
        size_t bytes = (size_t)r3d->decal_data_rows * W * 4u * sizeof(float);
        if (texels < r3d->decal_data_prev_texels) {
            memset(data + (size_t)texels * 4u, 0,
                   (size_t)(r3d->decal_data_prev_texels - texels) * 4u * sizeof(float));
        }
        if (sage_gpu_texture_upload(r3d->gpu, r3d->tex_decal_data, data, bytes) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
        memcpy(r3d->decal_data_prev, data, (size_t)texels * 4u * sizeof(float));
        r3d->decal_data_prev_texels = texels;
        r3d->stats.decal_upload_bytes += (uint64_t)bytes;
    }

    fubo->decal_grid[0] = (float)CX;
    fubo->decal_grid[1] = (float)CY;
    fubo->decal_grid[2] = (float)CZ;
    fubo->decal_grid[3] = 1.0f;
    fubo->decal_depth[0] = nearp;
    fubo->decal_depth[1] = farp;
    fubo->decal_depth[2] = slice_scale;
    fubo->decal_depth[3] = lnn;
    fubo->decal_layout[0] = (float)hdr_base;
    fubo->decal_layout[1] = (float)list_base;
    fubo->decal_layout[2] = (float)W;
    fubo->decal_layout[3] = r3d->tex_decal_atlas != SAGE_GPU_INVALID_HANDLE ? 3.0f : 0.0f;
    return SAGE_OK;
}

void sage_r3d_clear_probe_volume(SageRender3D* r3d) {
    if (!r3d) return;
    if (r3d->gpu) {
        sage_gpu_device_wait_idle(r3d->gpu);
        if (r3d->tex_probe_sh != SAGE_GPU_INVALID_HANDLE) {
            sage_gpu_texture_destroy(r3d->gpu, r3d->tex_probe_sh);
        }
        if (r3d->tex_probe_depth != SAGE_GPU_INVALID_HANDLE) {
            sage_gpu_texture_destroy(r3d->gpu, r3d->tex_probe_depth);
        }
    }
    r3d->tex_probe_sh = SAGE_GPU_INVALID_HANDLE;
    r3d->tex_probe_depth = SAGE_GPU_INVALID_HANDLE;
    r3d->has_probe_volume = 0;
    r3d->probe_count = 0u;
    r3d->probe_oct = 0u;
}

SageResult sage_r3d_set_probe_volume(SageRender3D* r3d, const SageProbeVolume* volume) {
    const SageProbeVolumeHeader* hdr;
    uint32_t count, oct;
    SageGpuTextureDesc td;
    SageGpuTexture new_sh = SAGE_GPU_INVALID_HANDLE;
    SageGpuTexture new_depth = SAGE_GPU_INVALID_HANDLE;
    uint16_t* data = NULL;
    SageAllocator alloc;
    if (!r3d) return SAGE_ERR_ARGUMENT;
    if (!volume) {
        sage_r3d_clear_probe_volume(r3d);
        return SAGE_OK;
    }
    hdr = &volume->header; /* Avoid a link dependency on sage_probe. */
    if (!hdr || hdr->version != SAGE_PRBE1_VERSION ||
        hdr->probe_count == 0u || hdr->oct_depth == 0u ||
        hdr->probe_count != hdr->dim_x * hdr->dim_y * hdr->dim_z) {
        return SAGE_ERR_ARGUMENT;
    }
    count = hdr->probe_count;
    oct = hdr->oct_depth;
    if (oct > SAGE_PROBE_OCT_MAX) return SAGE_ERR_ARGUMENT;
    alloc = sage_allocator_default();

    /* Metadata is copied so the CPU volume can be released after upload. */
    r3d->probe_count = count;
    r3d->probe_dim[0] = hdr->dim_x;
    r3d->probe_dim[1] = hdr->dim_y;
    r3d->probe_dim[2] = hdr->dim_z;
    r3d->probe_oct = oct;
    memcpy(r3d->probe_origin, hdr->origin, sizeof(r3d->probe_origin));
    memcpy(r3d->probe_spacing, hdr->spacing, sizeof(r3d->probe_spacing));
    memcpy(r3d->probe_bake_sky_zenith, hdr->bake_sky_zenith, sizeof(r3d->probe_bake_sky_zenith));
    memcpy(r3d->probe_bake_sky_horizon, hdr->bake_sky_horizon, sizeof(r3d->probe_bake_sky_horizon));
    memcpy(r3d->probe_bake_sun_direction, hdr->bake_sun_direction, sizeof(r3d->probe_bake_sun_direction));
    memcpy(r3d->probe_bake_sun_color, hdr->bake_sun_color, sizeof(r3d->probe_bake_sun_color));

    if (r3d->is_ink || !r3d->gpu) {
        r3d->has_probe_volume = 1;
        return SAGE_OK;
    }

    /* SH atlas: width = probe count, height = 12 rows (sky/sun/static x L1). */
    data = (uint16_t*)sage_alloc(&alloc, (size_t)count * 12u * 4u * sizeof(uint16_t));
    if (!data) return SAGE_ERR_NOMEM;
    for (uint32_t p = 0; p < count; ++p) {
        float valid = (volume->records[p].flags & 1u) ? 1.0f : 0.0f;
        for (uint32_t s = 0; s < SAGE_PROBE_SH_SPECIES; ++s) {
            for (uint32_t c = 0; c < SAGE_PROBE_SH_COEFFS; ++c) {
                uint32_t row = s * SAGE_PROBE_SH_COEFFS + c;
                const float* coeff = volume->sh +
                    ((size_t)p * SAGE_PROBE_SH_SPECIES + s) * SAGE_PROBE_SH_COEFFS * 3u + c * 3u;
                uint16_t* dst = data + ((size_t)row * count + (size_t)p) * 4u;
                dst[0] = sage_f32_to_f16(r3d_probe_f16_sanitize(coeff[0]));
                dst[1] = sage_f32_to_f16(r3d_probe_f16_sanitize(coeff[1]));
                dst[2] = sage_f32_to_f16(r3d_probe_f16_sanitize(coeff[2]));
                dst[3] = sage_f32_to_f16(valid);
            }
        }
    }
    memset(&td, 0, sizeof(td));
    td.width = count;
    td.height = 12u;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_sh) != SAGE_OK ||
        sage_gpu_texture_upload(r3d->gpu, new_sh, data,
                                (size_t)count * 12u * 4u * sizeof(uint16_t)) != SAGE_OK) {
        if (new_sh != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, new_sh);
        sage_free(&alloc, data);
        return SAGE_ERR_RENDER;
    }
    sage_free(&alloc, data);
    data = NULL;

    /* Octahedral depth atlas: width = probe count, height = oct*oct; (mean, mean^2). */
    data = (uint16_t*)sage_alloc(&alloc, (size_t)count * oct * oct * 4u * sizeof(uint16_t));
    if (!data) {
        sage_gpu_texture_destroy(r3d->gpu, new_sh);
        return SAGE_ERR_NOMEM;
    }
    for (uint32_t p = 0; p < count; ++p) {
        for (uint32_t t = 0; t < oct * oct; ++t) {
            const float* dv = volume->depth + ((size_t)p * oct * oct + t) * 2u;
            uint16_t* dst = data + ((size_t)t * count + (size_t)p) * 4u;
            dst[0] = sage_f32_to_f16(r3d_probe_f16_sanitize(dv[0]));
            dst[1] = sage_f32_to_f16(r3d_probe_f16_sanitize(dv[1]));
            dst[2] = 0u;
            dst[3] = sage_f32_to_f16(1.0f);
        }
    }
    memset(&td, 0, sizeof(td));
    td.width = count;
    td.height = oct * oct;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_depth) != SAGE_OK ||
        sage_gpu_texture_upload(r3d->gpu, new_depth, data,
                                (size_t)count * oct * oct * 4u * sizeof(uint16_t)) != SAGE_OK) {
        if (new_depth != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, new_depth);
        sage_gpu_texture_destroy(r3d->gpu, new_sh);
        sage_free(&alloc, data);
        return SAGE_ERR_RENDER;
    }
    sage_free(&alloc, data);

    sage_gpu_device_wait_idle(r3d->gpu);
    if (r3d->tex_probe_sh != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, r3d->tex_probe_sh);
    if (r3d->tex_probe_depth != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, r3d->tex_probe_depth);
    r3d->tex_probe_sh = new_sh;
    r3d->tex_probe_depth = new_depth;
    r3d->has_probe_volume = 1;
    return SAGE_OK;
}

void sage_r3d_clear_reflection_probe(SageRender3D* r3d) {
    if (!r3d) return;
    if (r3d->gpu && r3d->tex_refl_rad != SAGE_GPU_INVALID_HANDLE) {
        sage_gpu_device_wait_idle(r3d->gpu);
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_refl_rad);
    }
    r3d->tex_refl_rad = SAGE_GPU_INVALID_HANDLE;
    r3d->has_reflection_probe = 0;
    r3d->refl_intensity = 1.0f;
}

SageResult sage_r3d_set_reflection_probe(SageRender3D* r3d,
                                         const SageReflectionProbe* probe,
                                         float intensity) {
    SageGpuTextureDesc td;
    SageGpuTexture new_rad = SAGE_GPU_INVALID_HANDLE;
    uint32_t m;
    if (!r3d) return SAGE_ERR_ARGUMENT;
    if (!probe) {
        sage_r3d_clear_reflection_probe(r3d);
        return SAGE_OK;
    }
    if (!probe->rad_data || probe->rad_mip_count == 0u ||
        probe->rad_width == 0u || probe->rad_height == 0u ||
        probe->rad_mip_count > SAGE_IBL1_MAX_MIPS) {
        return SAGE_ERR_ARGUMENT;
    }
    memcpy(r3d->refl_box_min, probe->box_min, sizeof(r3d->refl_box_min));
    memcpy(r3d->refl_box_max, probe->box_max, sizeof(r3d->refl_box_max));
    memcpy(r3d->refl_capture, probe->capture_position, sizeof(r3d->refl_capture));
    r3d->refl_intensity = intensity > 0.0f ? intensity : 1.0f;
    if (r3d->is_ink || !r3d->gpu) {
        r3d->has_reflection_probe = 1;
        return SAGE_OK;
    }
    memset(&td, 0, sizeof(td));
    td.width = probe->rad_width;
    td.height = probe->rad_height;
    td.mip_levels = probe->rad_mip_count;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_rad) != SAGE_OK) return SAGE_ERR_RENDER;
    for (m = 0u; m < probe->rad_mip_count; ++m) {
        const SageIblMipDesc* md = &probe->rad_mips[m];
        if ((size_t)md->data_offset + (size_t)md->data_size > probe->rad_bytes) {
            sage_gpu_texture_destroy(r3d->gpu, new_rad);
            return SAGE_ERR_ARGUMENT;
        }
        if (sage_gpu_texture_upload_mip(r3d->gpu, new_rad, m,
                                        probe->rad_data + md->data_offset,
                                        md->data_size) != SAGE_OK) {
            sage_gpu_texture_destroy(r3d->gpu, new_rad);
            return SAGE_ERR_RENDER;
        }
    }
    sage_gpu_device_wait_idle(r3d->gpu);
    if (r3d->tex_refl_rad != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, r3d->tex_refl_rad);
    r3d->tex_refl_rad = new_rad;
    r3d->has_reflection_probe = 1;
    return SAGE_OK;
}

SageResult sage_r3d_set_bsdf_lut(SageRender3D* r3d, const SageTextureAssetView* lut_view) {
    const uint8_t* mip_bytes = NULL;
    size_t mip_size = 0u;
    SageGpuTextureDesc td;
    SageGpuTexture new_lut = SAGE_GPU_INVALID_HANDLE;
    if (!r3d || !lut_view || lut_view->width == 0u || lut_view->height == 0u) return SAGE_ERR_ARGUMENT;
    if (r3d->is_ink) {
        r3d->has_bsdf_lut = 1;
        return SAGE_OK;
    }
    if (sage_asset_texture_get_mip(lut_view, 0u, SAGE_GPU_FORMAT_RGBA16_FLOAT,
                                   &mip_bytes, &mip_size) != SAGE_OK ||
        !mip_bytes || mip_size == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(&td, 0, sizeof(td));
    td.width = lut_view->width;
    td.height = lut_view->height;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_lut) != SAGE_OK ||
        sage_gpu_texture_upload(r3d->gpu, new_lut, mip_bytes, mip_size) != SAGE_OK) {
        if (new_lut != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, new_lut);
        return SAGE_ERR_RENDER;
    }
    sage_gpu_device_wait_idle(r3d->gpu);
    if (r3d->tex_bsdf_lut != SAGE_GPU_INVALID_HANDLE) {
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_bsdf_lut);
    }
    r3d->tex_bsdf_lut = new_lut;
    r3d->has_bsdf_lut = 1;
    return SAGE_OK;
}

SageResult sage_r3d_set_sss_lut(SageRender3D* r3d, const SageTextureAssetView* lut_view) {
    const uint8_t* mip_bytes = NULL;
    size_t mip_size = 0u;
    SageGpuTextureDesc td;
    SageGpuTexture new_lut = SAGE_GPU_INVALID_HANDLE;
    if (!r3d || !lut_view || lut_view->width == 0u || lut_view->height == 0u) return SAGE_ERR_ARGUMENT;
    if (r3d->is_ink) return SAGE_OK;
    if (sage_asset_texture_get_mip(lut_view, 0u, SAGE_GPU_FORMAT_RGBA16_FLOAT,
                                   &mip_bytes, &mip_size) != SAGE_OK ||
        !mip_bytes || mip_size == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(&td, 0, sizeof(td));
    td.width = lut_view->width;
    td.height = lut_view->height;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(r3d->gpu, &td, &new_lut) != SAGE_OK ||
        sage_gpu_texture_upload(r3d->gpu, new_lut, mip_bytes, mip_size) != SAGE_OK) {
        if (new_lut != SAGE_GPU_INVALID_HANDLE) sage_gpu_texture_destroy(r3d->gpu, new_lut);
        return SAGE_ERR_RENDER;
    }
    sage_gpu_device_wait_idle(r3d->gpu);
    if (r3d->tex_sss_lut != SAGE_GPU_INVALID_HANDLE) {
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_sss_lut);
    }
    r3d->tex_sss_lut = new_lut;
    return SAGE_OK;
}

static int r3d_is_mobile_tbdr_gpu(const char* name) {
    return r3d_str_contains_ci(name, "mali") ||
           r3d_str_contains_ci(name, "immortalis") ||
           r3d_str_contains_ci(name, "powervr") ||
           r3d_str_contains_ci(name, "adreno");
}

void sage_r3d_set_sss_tier(SageRender3D* r3d, SageSssTier tier) {
    if (!r3d) return;
    if ((uint32_t)tier > (uint32_t)SAGE_SSS_TIER_DESKTOP_SEPARABLE) tier = SAGE_SSS_TIER_AUTO;
    r3d->sss_tier_req = tier;
    r3d->q_requested.sss_tier = (uint32_t)tier;
    r3d->q_active.sss_tier = (uint32_t)tier;
}

static SageSssTier r3d_resolve_sss_tier(const SageRender3D* r3d, uint32_t req);

SageSssTier sage_r3d_get_sss_tier(const SageRender3D* r3d) {
    if (!r3d) return SAGE_SSS_TIER_MOBILE_ONTILE;
    return r3d_resolve_sss_tier(r3d, (uint32_t)r3d->sss_tier_req);
}

void sage_r3d_set_material_lib(SageRender3D* r3d, const SageMaterialLib* lib) {
    if (!r3d) return;
    r3d->mat_lib = lib;
}

SageResult sage_r3d_add_point_light(SageRender3D* r3d, const SagePointLight3D* light) {
    if (!r3d || !light) return SAGE_ERR_ARGUMENT;
    if (r3d->point_light_count >= SAGE_R3D_MAX_POINT_LIGHTS) return SAGE_ERR_LIMIT;
    r3d->point_lights[r3d->point_light_count++] = *light;
    return SAGE_OK;
}

static void quat_rot_v3(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

SageResult sage_r3d_submit_mesh(SageRender3D* r3d,
                                SageMesh3D mesh,
                                const SageTransform* transform,
                                const SageMaterial3D* material,
                                int32_t cast_shadow) {
    const MeshSlot* ms;
    SageMaterial3D mat;
    SubmittedItem* it;
    float sc[3], rc[3], world_min[3], world_max[3];
    float hx, hy, hz, rad;

    if (!r3d || mesh == 0u || mesh > SAGE_R3D_MAX_MESHES || !transform) return SAGE_ERR_ARGUMENT;
    ms = &r3d->meshes[mesh - 1u];
    if (!ms->occupied) return SAGE_ERR_ARGUMENT;
    if (r3d->item_count >= SAGE_R3D_MAX_SUBMITTED) return SAGE_ERR_LIMIT;

    mat = material ? *material : sage_r3d_material_default();

    /* Rotation-safe bounding sphere around transformed mesh AABB center (works for off-center baked scenes) */
    sc[0] = 0.5f * (ms->aabb_min[0] + ms->aabb_max[0]) * transform->scale[0];
    sc[1] = 0.5f * (ms->aabb_min[1] + ms->aabb_max[1]) * transform->scale[1];
    sc[2] = 0.5f * (ms->aabb_min[2] + ms->aabb_max[2]) * transform->scale[2];
    quat_rot_v3(transform->rotation_xyzw, sc, rc);
    hx = 0.5f * (ms->aabb_max[0] - ms->aabb_min[0]) * fabsf(transform->scale[0]);
    hy = 0.5f * (ms->aabb_max[1] - ms->aabb_min[1]) * fabsf(transform->scale[1]);
    hz = 0.5f * (ms->aabb_max[2] - ms->aabb_min[2]) * fabsf(transform->scale[2]);
    rad = sqrtf(hx * hx + hy * hy + hz * hz);
    world_min[0] = transform->position_m[0] + rc[0] - rad;
    world_min[1] = transform->position_m[1] + rc[1] - rad;
    world_min[2] = transform->position_m[2] + rc[2] - rad;
    world_max[0] = transform->position_m[0] + rc[0] + rad;
    world_max[1] = transform->position_m[1] + rc[1] + rad;
    world_max[2] = transform->position_m[2] + rc[2] + rad;

    r3d->stats.instances_submitted++;
    it = &r3d->items[r3d->item_count++];
    it->mesh = mesh;
    it->has_motion = 0;
    it->inst_offset = 0u;
    it->inst_count = 0u;
    it->albedo_tex = mat.albedo_tex;
    it->orm_tex = mat.orm_tex;
    it->normal_tex = mat.normal_tex;
    it->mat_handle = SAGE_MATERIAL_INVALID_HANDLE;
    it->has_sss = 0;
    it->has_motion = 0;
    it->cast_shadow = cast_shadow ? 1 : 0;
    it->world_center[0] = transform->position_m[0] + rc[0];
    it->world_center[1] = transform->position_m[1] + rc[1];
    it->world_center[2] = transform->position_m[2] + rc[2];
    it->world_radius = rad;
    it->visible_camera = sage_frustum_intersects_aabb(&r3d->frustum, world_min, world_max);
    it->visible_shadow_far = it->cast_shadow
                                 ? sage_frustum_intersects_aabb(&r3d->shadow_frustum_far, world_min, world_max)
                                 : 0;
    it->visible_shadow_near = it->cast_shadow
                                  ? sage_frustum_intersects_aabb(&r3d->shadow_frustum_near, world_min, world_max)
                                  : 0;
    if (!it->visible_camera) {
        r3d->stats.instances_culled++;
    } else {
        r3d->stats.instances_drawn++;
    }

    it->gpu.pos_pad[0] = transform->position_m[0];
    it->gpu.pos_pad[1] = transform->position_m[1];
    it->gpu.pos_pad[2] = transform->position_m[2];
    it->gpu.pos_pad[3] = 0.0f;
    it->gpu.scale_pad[0] = transform->scale[0];
    it->gpu.scale_pad[1] = transform->scale[1];
    it->gpu.scale_pad[2] = transform->scale[2];
    it->gpu.scale_pad[3] = 0.0f; /* M25 receiving layers, set once the bucket is known */
    it->gpu.quat[0] = transform->rotation_xyzw[0];
    it->gpu.quat[1] = transform->rotation_xyzw[1];
    it->gpu.quat[2] = transform->rotation_xyzw[2];
    it->gpu.quat[3] = transform->rotation_xyzw[3];
    it->gpu.albedo_rough[0] = mat.base_color[0];
    it->gpu.albedo_rough[1] = mat.base_color[1];
    it->gpu.albedo_rough[2] = mat.base_color[2];
    it->gpu.albedo_rough[3] = mat.roughness;
    it->gpu.metal_emis_ao[0] = mat.metallic;
    it->gpu.metal_emis_ao[1] = mat.emissive;
    it->gpu.metal_emis_ao[2] = mat.ao > 0.0f ? mat.ao : 1.0f;
    {
        float cx = transform->position_m[0] + rc[0] - r3d->camera.position[0];
        float cy = transform->position_m[1] + rc[1] - r3d->camera.position[1];
        float cz = transform->position_m[2] + rc[2] - r3d->camera.position[2];
        it->cam_dist2 = cx * cx + cy * cy + cz * cz;
    }
    if (mat.alpha_cutoff > 0.01f) {
        it->render_bucket = 1; /* Alpha-cutout */
        it->gpu.metal_emis_ao[3] = mat.alpha_cutoff;
    } else if (mat.base_color[3] > 0.01f && mat.base_color[3] < 0.99f) {
        it->render_bucket = 2; /* Translucent / glass */
        it->gpu.metal_emis_ao[3] = mat.base_color[3];
    } else {
        it->render_bucket = 0; /* Pure opaque (Early-Z / HSR) */
        it->gpu.metal_emis_ao[3] = 1.0f;
    }
    /* M25: decals land on opaque and cutout surfaces only. */
    it->gpu.scale_pad[3] = it->render_bucket <= 1 ? (float)r3d->submit_layers : 0.0f;
    return SAGE_OK;
}

static void r3d_fill_instance_gpu(SageR3DInstanceGpu* g,
                                  const SageTransform* tf,
                                  const SageMaterial3D* mat) {
    g->pos_pad[0] = tf->position_m[0];
    g->pos_pad[1] = tf->position_m[1];
    g->pos_pad[2] = tf->position_m[2];
    g->pos_pad[3] = 0.0f;
    g->scale_pad[0] = tf->scale[0];
    g->scale_pad[1] = tf->scale[1];
    g->scale_pad[2] = tf->scale[2];
    g->scale_pad[3] = 0.0f;
    g->quat[0] = tf->rotation_xyzw[0];
    g->quat[1] = tf->rotation_xyzw[1];
    g->quat[2] = tf->rotation_xyzw[2];
    g->quat[3] = tf->rotation_xyzw[3];
    g->albedo_rough[0] = mat->base_color[0];
    g->albedo_rough[1] = mat->base_color[1];
    g->albedo_rough[2] = mat->base_color[2];
    g->albedo_rough[3] = mat->roughness;
    g->metal_emis_ao[0] = mat->metallic;
    g->metal_emis_ao[1] = mat->emissive;
    g->metal_emis_ao[2] = mat->ao > 0.0f ? mat->ao : 1.0f;
    g->metal_emis_ao[3] = mat->alpha_cutoff > 0.01f ? mat->alpha_cutoff : 1.0f;
}

/*
 * M9 instanced draw group: one submitted item carrying `count` GPU instances
 * (per-instance transforms + optional per-instance materials). Keeps dense
 * foliage/props within the per-cell prop budget while drawing in batches of
 * SAGE_R3D_MAX_INSTANCES_PER_BATCH. `mats` may be NULL (single material).
 */
SageResult sage_r3d_submit_mesh_instanced(SageRender3D* r3d,
                                          SageMesh3D mesh,
                                          const SageTransform* transforms,
                                          const SageMaterial3D* mats,
                                          uint32_t count,
                                          int32_t cast_shadow) {
    const MeshSlot* ms;
    SageMaterial3D mat0;
    SubmittedItem* it;
    float umin[3], umax[3];
    uint32_t k;

    if (!r3d || mesh == 0u || mesh > SAGE_R3D_MAX_MESHES || !transforms || count == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    if (count == 1u) {
        return sage_r3d_submit_mesh(r3d, mesh, &transforms[0], mats ? &mats[0] : NULL, cast_shadow);
    }
    ms = &r3d->meshes[mesh - 1u];
    if (!ms->occupied) return SAGE_ERR_ARGUMENT;
    if (r3d->item_count >= SAGE_R3D_MAX_SUBMITTED) return SAGE_ERR_LIMIT;
    if (r3d->inst_scratch_used + count > 32768u) return SAGE_ERR_LIMIT;
    if (r3d->inst_scratch_used + count > r3d->inst_scratch_cap) {
        uint32_t ncap = r3d->inst_scratch_cap ? r3d->inst_scratch_cap : 4096u;
        while (ncap < r3d->inst_scratch_used + count) ncap *= 2u;
        SageR3DInstanceGpu* ns = (SageR3DInstanceGpu*)sage_realloc(
            &r3d->allocator, r3d->inst_scratch, (size_t)ncap * sizeof(SageR3DInstanceGpu));
        if (!ns) return SAGE_ERR_NOMEM;
        r3d->inst_scratch = ns;
        r3d->inst_scratch_cap = ncap;
    }
    mat0 = mats ? mats[0] : sage_r3d_material_default();

    umin[0] = umin[1] = umin[2] = 1e30f;
    umax[0] = umax[1] = umax[2] = -1e30f;
    for (k = 0u; k < count; ++k) {
        const SageTransform* tf = &transforms[k];
        const SageMaterial3D mk = mats ? mats[k] : mat0;
        float sc[3], rc[3], hx, hy, hz, rad;
        sc[0] = 0.5f * (ms->aabb_min[0] + ms->aabb_max[0]) * tf->scale[0];
        sc[1] = 0.5f * (ms->aabb_min[1] + ms->aabb_max[1]) * tf->scale[1];
        sc[2] = 0.5f * (ms->aabb_min[2] + ms->aabb_max[2]) * tf->scale[2];
        quat_rot_v3(tf->rotation_xyzw, sc, rc);
        hx = 0.5f * (ms->aabb_max[0] - ms->aabb_min[0]) * fabsf(tf->scale[0]);
        hy = 0.5f * (ms->aabb_max[1] - ms->aabb_min[1]) * fabsf(tf->scale[1]);
        hz = 0.5f * (ms->aabb_max[2] - ms->aabb_min[2]) * fabsf(tf->scale[2]);
        rad = sqrtf(hx * hx + hy * hy + hz * hz);
        if (tf->position_m[0] + rc[0] - rad < umin[0]) umin[0] = tf->position_m[0] + rc[0] - rad;
        if (tf->position_m[1] + rc[1] - rad < umin[1]) umin[1] = tf->position_m[1] + rc[1] - rad;
        if (tf->position_m[2] + rc[2] - rad < umin[2]) umin[2] = tf->position_m[2] + rc[2] - rad;
        if (tf->position_m[0] + rc[0] + rad > umax[0]) umax[0] = tf->position_m[0] + rc[0] + rad;
        if (tf->position_m[1] + rc[1] + rad > umax[1]) umax[1] = tf->position_m[1] + rc[1] + rad;
        if (tf->position_m[2] + rc[2] + rad > umax[2]) umax[2] = tf->position_m[2] + rc[2] + rad;
        r3d_fill_instance_gpu(&r3d->inst_scratch[r3d->inst_scratch_used + k], tf, &mk);
    }

    r3d->stats.instances_submitted += count;
    it = &r3d->items[r3d->item_count++];
    it->mesh = mesh;
    it->inst_offset = r3d->inst_scratch_used;
    it->inst_count = count;
    r3d->inst_scratch_used += count;
    it->albedo_tex = mat0.albedo_tex;
    it->orm_tex = mat0.orm_tex;
    it->normal_tex = mat0.normal_tex;
    it->mat_handle = SAGE_MATERIAL_INVALID_HANDLE;
    it->has_sss = 0;
    it->cast_shadow = cast_shadow ? 1 : 0;
    it->world_center[0] = 0.5f * (umin[0] + umax[0]);
    it->world_center[1] = 0.5f * (umin[1] + umax[1]);
    it->world_center[2] = 0.5f * (umin[2] + umax[2]);
    it->world_radius = 0.5f * sqrtf((umax[0] - umin[0]) * (umax[0] - umin[0]) +
                                   (umax[1] - umin[1]) * (umax[1] - umin[1]) +
                                   (umax[2] - umin[2]) * (umax[2] - umin[2]));
    it->visible_camera = sage_frustum_intersects_aabb(&r3d->frustum, umin, umax);
    it->visible_shadow_far = it->cast_shadow
                                 ? sage_frustum_intersects_aabb(&r3d->shadow_frustum_far, umin, umax)
                                 : 0;
    it->visible_shadow_near = it->cast_shadow
                                  ? sage_frustum_intersects_aabb(&r3d->shadow_frustum_near, umin, umax)
                                  : 0;
    if (!it->visible_camera) r3d->stats.instances_culled += count;
    else r3d->stats.instances_drawn += count;
    it->gpu = r3d->inst_scratch[it->inst_offset];
    {
        float cx = it->world_center[0] - r3d->camera.position[0];
        float cy = it->world_center[1] - r3d->camera.position[1];
        float cz = it->world_center[2] - r3d->camera.position[2];
        it->cam_dist2 = cx * cx + cy * cy + cz * cz;
    }
    if (mat0.alpha_cutoff > 0.01f) it->render_bucket = 1;
    else if (mat0.base_color[3] > 0.01f && mat0.base_color[3] < 0.99f) it->render_bucket = 2;
    else it->render_bucket = 0;
    return SAGE_OK;
}

static uint32_t r3d_register_frame_material(SageRender3D* r3d,
                                            SageMaterialHandle handle,
                                            const SageMaterialDesc* desc) {
    uint32_t i;
    for (i = 0u; i < r3d->frame_mat_count; ++i) {
        if (r3d->frame_mat_handles[i] == handle) {
            return i + 1u; /* 1-based shader index */
        }
    }
    if (r3d->frame_mat_count >= SAGE_R3D_MAX_FRAME_MATERIALS) {
        return 0u; /* Overflow: fall back gracefully to legacy per-instance PBR */
    }
    i = r3d->frame_mat_count++;
    r3d->frame_mat_handles[i] = handle;
    sage_material_pack_gpu(desc, &r3d->frame_mat_table[i]);
    return i + 1u;
}

SageResult sage_r3d_submit_mesh_mat(SageRender3D* r3d,
                                    SageMesh3D mesh,
                                    const SageTransform* transform,
                                    SageMaterialHandle mat_handle,
                                    int32_t cast_shadow) {
    const MeshSlot* ms;
    const SageMaterialDesc* md;
    SageMaterialDesc wet_desc;
    SubmittedItem* it;
    float sc[3], rc[3], world_min[3], world_max[3];
    float hx, hy, hz, rad;
    uint32_t gpu_slot;
    SageMaterialBucket bucket;

    if (!r3d || mesh == 0u || mesh > SAGE_R3D_MAX_MESHES || !transform) return SAGE_ERR_ARGUMENT;
    ms = &r3d->meshes[mesh - 1u];
    if (!ms->occupied) return SAGE_ERR_ARGUMENT;
    if (r3d->item_count >= SAGE_R3D_MAX_SUBMITTED) return SAGE_ERR_LIMIT;

    md = (r3d->mat_lib && mat_handle != SAGE_MATERIAL_INVALID_HANDLE)
             ? sage_material_lib_get(r3d->mat_lib, mat_handle)
             : NULL;
    if (!md) {
        return sage_r3d_submit_mesh(r3d, mesh, transform, NULL, cast_shadow);
    }

    /* Optionally couple live weather wetness into porous materials */
    wet_desc = *md;
    if (r3d->sky) {
        const SageWeatherState* ws = sage_sky_state(r3d->sky);
        if (ws && ws->wetness > 0.01f && wet_desc.wetness_porosity > 0.01f) {
            sage_material_apply_wetness(&wet_desc, ws->wetness, &wet_desc);
        }
    }
    gpu_slot = r3d_register_frame_material(r3d, mat_handle, &wet_desc);
    bucket = sage_material_classify_bucket(&wet_desc);

    sc[0] = 0.5f * (ms->aabb_min[0] + ms->aabb_max[0]) * transform->scale[0];
    sc[1] = 0.5f * (ms->aabb_min[1] + ms->aabb_max[1]) * transform->scale[1];
    sc[2] = 0.5f * (ms->aabb_min[2] + ms->aabb_max[2]) * transform->scale[2];
    quat_rot_v3(transform->rotation_xyzw, sc, rc);
    hx = 0.5f * (ms->aabb_max[0] - ms->aabb_min[0]) * fabsf(transform->scale[0]);
    hy = 0.5f * (ms->aabb_max[1] - ms->aabb_min[1]) * fabsf(transform->scale[1]);
    hz = 0.5f * (ms->aabb_max[2] - ms->aabb_min[2]) * fabsf(transform->scale[2]);
    rad = sqrtf(hx * hx + hy * hy + hz * hz);
    world_min[0] = transform->position_m[0] + rc[0] - rad;
    world_min[1] = transform->position_m[1] + rc[1] - rad;
    world_min[2] = transform->position_m[2] + rc[2] - rad;
    world_max[0] = transform->position_m[0] + rc[0] + rad;
    world_max[1] = transform->position_m[1] + rc[1] + rad;
    world_max[2] = transform->position_m[2] + rc[2] + rad;

    r3d->stats.instances_submitted++;
    it = &r3d->items[r3d->item_count++];
    it->mesh = mesh;
    it->has_motion = 0;
    it->inst_offset = 0u;
    it->inst_count = 0u;
    it->albedo_tex = (SageTexture3D)wet_desc.albedo_tex;
    it->orm_tex = (SageTexture3D)wet_desc.orm_tex;
    it->normal_tex = (SageTexture3D)wet_desc.normal_tex;
    it->mat_handle = mat_handle;
    it->cast_shadow = (cast_shadow && bucket != SAGE_MAT_BUCKET_TRANSMISSIVE) ? 1 : 0;
    it->world_center[0] = transform->position_m[0] + rc[0];
    it->world_center[1] = transform->position_m[1] + rc[1];
    it->world_center[2] = transform->position_m[2] + rc[2];
    it->world_radius = rad;
    it->visible_camera = sage_frustum_intersects_aabb(&r3d->frustum, world_min, world_max);
    it->visible_shadow_far = it->cast_shadow
                                 ? sage_frustum_intersects_aabb(&r3d->shadow_frustum_far, world_min, world_max)
                                 : 0;
    it->visible_shadow_near = it->cast_shadow
                                  ? sage_frustum_intersects_aabb(&r3d->shadow_frustum_near, world_min, world_max)
                                  : 0;
    if (!it->visible_camera) {
        r3d->stats.instances_culled++;
    } else {
        r3d->stats.instances_drawn++;
    }

    it->gpu.pos_pad[0] = transform->position_m[0];
    it->gpu.pos_pad[1] = transform->position_m[1];
    it->gpu.pos_pad[2] = transform->position_m[2];
    it->gpu.pos_pad[3] = (float)gpu_slot;
    it->gpu.scale_pad[0] = transform->scale[0];
    it->gpu.scale_pad[1] = transform->scale[1];
    it->gpu.scale_pad[2] = transform->scale[2];
    it->gpu.scale_pad[3] = 0.0f; /* M25 receiving layers, set once the bucket is known */
    it->gpu.quat[0] = transform->rotation_xyzw[0];
    it->gpu.quat[1] = transform->rotation_xyzw[1];
    it->gpu.quat[2] = transform->rotation_xyzw[2];
    it->gpu.quat[3] = transform->rotation_xyzw[3];
    it->gpu.albedo_rough[0] = wet_desc.base_color[0] * wet_desc.base_weight;
    it->gpu.albedo_rough[1] = wet_desc.base_color[1] * wet_desc.base_weight;
    it->gpu.albedo_rough[2] = wet_desc.base_color[2] * wet_desc.base_weight;
    it->gpu.albedo_rough[3] = wet_desc.roughness;
    it->gpu.metal_emis_ao[0] = wet_desc.metallic;
    it->gpu.metal_emis_ao[1] = wet_desc.emissive_strength;
    it->gpu.metal_emis_ao[2] = wet_desc.ao > 0.0f ? wet_desc.ao : 1.0f;
    {
        float cx = it->world_center[0] - r3d->camera.position[0];
        float cy = it->world_center[1] - r3d->camera.position[1];
        float cz = it->world_center[2] - r3d->camera.position[2];
        it->cam_dist2 = cx * cx + cy * cy + cz * cz;
    }
    it->render_bucket = (int32_t)bucket;
    it->has_sss = (bucket == SAGE_MAT_BUCKET_OPAQUE &&
                   (sage_material_compute_lobe_flags(&wet_desc) & SAGE_MAT_LOBE_SUBSURFACE) != 0u &&
                   wet_desc.subsurface_weight > 0.001f) ? 1 : 0;
    if (it->has_sss && it->visible_camera && !r3d->has_active_sss_desc) {
        r3d->active_sss_desc = wet_desc;
        r3d->has_active_sss_desc = 1;
    }
    if (bucket == SAGE_MAT_BUCKET_CUTOUT) {
        it->gpu.metal_emis_ao[3] = wet_desc.alpha_cutoff;
    } else if (bucket == SAGE_MAT_BUCKET_TRANSLUCENT) {
        it->gpu.metal_emis_ao[3] = wet_desc.opacity;
    } else {
        it->gpu.metal_emis_ao[3] = 1.0f;
    }
    /* M25: decals land on opaque, cutout and SSS surfaces only. */
    it->gpu.scale_pad[3] = (bucket == SAGE_MAT_BUCKET_OPAQUE || bucket == SAGE_MAT_BUCKET_CUTOUT)
                               ? (float)r3d->submit_layers : 0.0f;
    return SAGE_OK;
}

void sage_r3d_debug_line(SageRender3D* r3d,
                         const float a[3],
                         const float b[3],
                         const float color_rgb[3]) {
    SageR3DDebugVert* v;
    if (!r3d || !a || !b || !color_rgb) return;
    if (r3d->debug_vert_count + 2u > SAGE_R3D_MAX_DEBUG_LINES * 2u) return;
    v = &r3d->debug_verts[r3d->debug_vert_count];
    memcpy(v[0].pos, a, sizeof(float) * 3u);
    memcpy(v[0].color, color_rgb, sizeof(float) * 3u);
    memcpy(v[1].pos, b, sizeof(float) * 3u);
    memcpy(v[1].color, color_rgb, sizeof(float) * 3u);
    r3d->debug_vert_count += 2u;
    r3d->stats.debug_lines++;
}

void sage_r3d_debug_aabb(SageRender3D* r3d,
                         const float mn[3],
                         const float mx[3],
                         const float color_rgb[3]) {
    const float c[8][3] = {
        {mn[0], mn[1], mn[2]}, {mx[0], mn[1], mn[2]},
        {mx[0], mx[1], mn[2]}, {mn[0], mx[1], mn[2]},
        {mn[0], mn[1], mx[2]}, {mx[0], mn[1], mx[2]},
        {mx[0], mx[1], mx[2]}, {mn[0], mx[1], mx[2]}
    };
    static const int edges[12][2] = {
        {0,1},{1,2},{2,3},{3,0},
        {4,5},{5,6},{6,7},{7,4},
        {0,4},{1,5},{2,6},{3,7}
    };
    int i;
    for (i = 0; i < 12; ++i) {
        sage_r3d_debug_line(r3d, c[edges[i][0]], c[edges[i][1]], color_rgb);
    }
}

void sage_r3d_debug_ray(SageRender3D* r3d,
                        const float origin[3],
                        const float dir[3],
                        float length,
                        const float color_rgb[3]) {
    float end[3];
    if (!origin || !dir) return;
    end[0] = origin[0] + dir[0] * length;
    end[1] = origin[1] + dir[1] * length;
    end[2] = origin[2] + dir[2] * length;
    sage_r3d_debug_line(r3d, origin, end, color_rgb);
}

void sage_r3d_debug_grid(SageRender3D* r3d,
                         float half_extent,
                         float spacing,
                         float y_height,
                         const float color_rgb[3]) {
    float v;
    if (!r3d || spacing <= 0.05f || half_extent <= 0.0f) return;
    for (v = -half_extent; v <= half_extent + 0.001f; v += spacing) {
        float a1[3] = {v, y_height, -half_extent}, b1[3] = {v, y_height, half_extent};
        float a2[3] = {-half_extent, y_height, v}, b2[3] = {half_extent, y_height, v};
        sage_r3d_debug_line(r3d, a1, b1, color_rgb);
        sage_r3d_debug_line(r3d, a2, b2, color_rgb);
    }
}

void sage_r3d_debug_physics_world(SageRender3D* r3d,
                                  SageWorld* world,
                                  const float dynamic_rgb[3],
                                  const float static_rgb[3]) {
    SagePhysicsBodyView pbv;
    SageTransformView tv;
    uint32_t i, j;
    if (!r3d || !world) return;
    if (sage_ecs_physics_body_view(world, &pbv) != SAGE_OK ||
        sage_ecs_transform_view(world, &tv) != SAGE_OK) {
        return;
    }
    for (i = 0u; i < pbv.count; ++i) {
        const SagePhysicsBody* b = &pbv.components[i];
        const SageTransform* t = NULL;
        float hx, hy, hz, mn[3], mx[3];
        const float* col;
        for (j = 0u; j < tv.count; ++j) {
            if (tv.entities[j] == pbv.entities[i]) { t = &tv.components[j]; break; }
        }
        if (!t) continue;
        if (b->shape == SAGE_PHYSICS_SHAPE_SPHERE) {
            hx = hy = hz = b->dimensions_m[0];
        } else {
            hx = b->dimensions_m[0]; hy = b->dimensions_m[1]; hz = b->dimensions_m[2];
        }
        mn[0] = t->position_m[0] - hx; mn[1] = t->position_m[1] - hy; mn[2] = t->position_m[2] - hz;
        mx[0] = t->position_m[0] + hx; mx[1] = t->position_m[1] + hy; mx[2] = t->position_m[2] + hz;
        col = (b->flags & (SAGE_PHYSICS_BODY_STATIC | SAGE_PHYSICS_BODY_KINEMATIC))
                  ? static_rgb : dynamic_rgb;
        sage_r3d_debug_aabb(r3d, mn, mx, col);
    }
}

void sage_r3d_set_overlay_callback(SageRender3D* r3d,
                                   SageRender3DOverlayFn fn,
                                   void* user_data) {
    if (!r3d) return;
    r3d->overlay_fn = fn;
    r3d->overlay_ud = user_data;
}

/* =========================================================================
 * Frame Execution: Shadow Pass -> HDR PBR + Debug -> Combined Post Pass
 * =========================================================================*/
static SageGpuBuffer acquire_batch_ubo(SageRender3D* r3d) {
    uint32_t idx = (r3d->batch_cursor++) % SAGE_R3D_MAX_BATCH_UBOS;
    if (r3d->ubo_batches[idx] == SAGE_GPU_INVALID_HANDLE) {
        SageGpuBufferDesc bd;
        memset(&bd, 0, sizeof(bd));
        bd.size_bytes = sizeof(SageR3DBatchUbo);
        bd.usage = SAGE_GPU_BUFFER_UNIFORM;
        bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
        if (sage_gpu_buffer_create(r3d->gpu, &bd, &r3d->ubo_batches[idx]) != SAGE_OK) {
            return SAGE_GPU_INVALID_HANDLE;
        }
    }
    return r3d->ubo_batches[idx];
}

static SageGpuTexture resolve_r3d_tex(const SageRender3D* r3d, SageTexture3D h, SageGpuTexture fallback) {
    if (h > 0u && h <= SAGE_R3D_MAX_TEXTURES &&
        r3d->textures[h - 1u].occupied &&
        r3d->textures[h - 1u].tex != SAGE_GPU_INVALID_HANDLE) {
        return r3d->textures[h - 1u].tex;
    }
    return fallback;
}

static SageResult flush_mesh_batch(SageRender3D* r3d,
                                   const MeshSlot* ms,
                                   const SageR3DBatchUbo* batch,
                                   uint32_t bcount,
                                   int shadow_pass,
                                   SageTexture3D albedo_tex,
                                   SageTexture3D orm_tex,
                                   SageTexture3D normal_tex) {
    SageGpuBuffer ubo_b = acquire_batch_ubo(r3d);
    if (ubo_b == SAGE_GPU_INVALID_HANDLE) return SAGE_ERR_RENDER;
    if (sage_gpu_buffer_upload(r3d->gpu, ubo_b, 0u, batch,
                               bcount * sizeof(SageR3DInstanceGpu)) != SAGE_OK ||
        sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 1u, ubo_b) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (!shadow_pass) {
        if (sage_gpu_cmd_bind_texture(r3d->gpu, 4u, resolve_r3d_tex(r3d, albedo_tex, r3d->tex_white), r3d->samp_repeat) != SAGE_OK ||
            sage_gpu_cmd_bind_texture(r3d->gpu, 5u, resolve_r3d_tex(r3d, orm_tex, r3d->tex_white), r3d->samp_repeat) != SAGE_OK ||
            sage_gpu_cmd_bind_texture(r3d->gpu, 6u, resolve_r3d_tex(r3d, normal_tex, r3d->tex_flat_normal), r3d->samp_repeat) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
    }
    if (sage_gpu_cmd_bind_vertex_buffer(r3d->gpu, ms->vb, 0u) != SAGE_OK ||
        sage_gpu_cmd_bind_index_buffer(r3d->gpu, ms->ib, 0u, SAGE_GPU_INDEX_UINT32) != SAGE_OK ||
        sage_gpu_cmd_draw_indexed(r3d->gpu, ms->index_count, bcount, 0u, 0, 0u) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    r3d->stats.draw_calls++;
    r3d->stats.triangles_drawn += (ms->index_count / 3u) * bcount;
    return SAGE_OK;
}

/*
 * pass_mode:
 *   0 = Camera PBR pass (filtered by bucket: 0=opaque, 1=cutout, 2=translucent, 3=transmissive BTDF)
 *   1 = Far shadow cascade (all shadow casters)
 *   2 = Near shadow cascade (all shadow casters)
 *   3 = Depth-only pre-pass (bucket 0 opaque only, no texture binds)
 * sss_filter: -1 = any, 0 = non-SSS only, 1 = SSS items only
 */
static SageResult draw_batched_meshes(SageRender3D* r3d, int pass_mode, int bucket_filter, int sss_filter) {
    int depth_only = (pass_mode != 0);
    SageR3DBatchUbo batch;
    uint32_t m_idx;

    /* Translucent / transmissive buckets: sort back-to-front by camera distance */
    if (pass_mode == 0 && (bucket_filter == 2 || bucket_filter == 3)) {
        uint32_t sorted[256];
        uint32_t scount = 0u;
        uint32_t i, j;
        for (i = 0u; i < r3d->item_count && scount < 256u; ++i) {
            const SubmittedItem* it = &r3d->items[i];
            if (it->visible_camera && it->render_bucket == bucket_filter) {
                sorted[scount++] = i;
            }
        }
        /* Insertion sort descending by cam_dist2 (farthest first) */
        for (i = 1u; i < scount; ++i) {
            uint32_t key = sorted[i];
            float kd = r3d->items[key].cam_dist2;
            j = i;
            while (j > 0u && r3d->items[sorted[j - 1u]].cam_dist2 < kd) {
                sorted[j] = sorted[j - 1u];
                j--;
            }
            sorted[j] = key;
        }
        for (i = 0u; i < scount; ++i) {
            const SubmittedItem* it = &r3d->items[sorted[i]];
            const MeshSlot* ms = &r3d->meshes[it->mesh - 1u];
            if (!ms->occupied) continue;
            batch.inst[0] = it->gpu;
            if (flush_mesh_batch(r3d, ms, &batch, 1u, 0,
                                 it->albedo_tex, it->orm_tex, it->normal_tex) != SAGE_OK) {
                return SAGE_ERR_RENDER;
            }
        }
        return SAGE_OK;
    }

    for (m_idx = 0u; m_idx < SAGE_R3D_MAX_MESHES; ++m_idx) {
        const MeshSlot* ms = &r3d->meshes[m_idx];
        uint32_t bcount = 0u;
        SageTexture3D cur_albedo = SAGE_R3D_INVALID_TEXTURE;
        SageTexture3D cur_orm = SAGE_R3D_INVALID_TEXTURE;
        SageTexture3D cur_normal = SAGE_R3D_INVALID_TEXTURE;
        uint32_t i;
        if (!ms->occupied) continue;

        for (i = 0u; i < r3d->item_count; ++i) {
            const SubmittedItem* it = &r3d->items[i];
            if (it->mesh != (m_idx + 1u)) continue;
            if (pass_mode == 1 && !it->visible_shadow_far) continue;
            if (pass_mode == 2 && !it->visible_shadow_near) continue;
            if ((pass_mode == 0 || pass_mode == 3) && !it->visible_camera) continue;
            if (bucket_filter >= 0 && it->render_bucket != bucket_filter) continue;
            if (sss_filter >= 0 && it->has_sss != sss_filter) continue;

            if (bcount > 0u && !depth_only &&
                (it->albedo_tex != cur_albedo || it->orm_tex != cur_orm || it->normal_tex != cur_normal)) {
                if (flush_mesh_batch(r3d, ms, &batch, bcount, depth_only, cur_albedo, cur_orm, cur_normal) != SAGE_OK) {
                    return SAGE_ERR_RENDER;
                }
                bcount = 0u;
            }
            if (bcount == 0u) {
                cur_albedo = it->albedo_tex;
                cur_orm = it->orm_tex;
                cur_normal = it->normal_tex;
            }
            if (it->inst_count > 1u) {
                uint32_t k;
                for (k = 0u; k < it->inst_count; ++k) {
                    batch.inst[bcount++] = r3d->inst_scratch[it->inst_offset + k];
                    if (bcount == SAGE_R3D_MAX_INSTANCES_PER_BATCH) {
                        if (flush_mesh_batch(r3d, ms, &batch, bcount, depth_only,
                                             cur_albedo, cur_orm, cur_normal) != SAGE_OK) {
                            return SAGE_ERR_RENDER;
                        }
                        bcount = 0u;
                    }
                }
            } else {
                batch.inst[bcount++] = it->gpu;
                if (bcount == SAGE_R3D_MAX_INSTANCES_PER_BATCH) {
                    if (flush_mesh_batch(r3d, ms, &batch, bcount, depth_only, cur_albedo, cur_orm, cur_normal) != SAGE_OK) {
                        return SAGE_ERR_RENDER;
                    }
                    bcount = 0u;
                }
            }
        }
        if (bcount > 0u) {
            if (flush_mesh_batch(r3d, ms, &batch, bcount, depth_only, cur_albedo, cur_orm, cur_normal) != SAGE_OK) {
                return SAGE_ERR_RENDER;
            }
        }
    }
    return SAGE_OK;
}

/* M22: draws items that have a previous transform into the bound motion pass.
 * The batch UBO holds (current, previous) instance pairs. Returns items drawn. */
static uint32_t r3d_count_motion_items(const SageRender3D* r3d) {
    uint32_t i, n = 0u;
    for (i = 0u; i < r3d->item_count; ++i) {
        const SubmittedItem* it = &r3d->items[i];
        if (it->has_motion && it->visible_camera && (it->render_bucket == 0 || it->render_bucket == 1)) n++;
    }
    return n;
}

static SageResult draw_motion_items(SageRender3D* r3d, uint32_t* out_drawn) {
    SageR3DBatchUbo batch;
    uint32_t m_idx;
    const uint32_t max_pairs = SAGE_R3D_MAX_INSTANCES_PER_BATCH / 2u;
    *out_drawn = 0u;
    for (m_idx = 0u; m_idx < SAGE_R3D_MAX_MESHES; ++m_idx) {
        const MeshSlot* ms = &r3d->meshes[m_idx];
        uint32_t pairs = 0u, i;
        if (!ms->occupied) continue;
        for (i = 0u; i <= r3d->item_count; ++i) {
            int flush = (i == r3d->item_count);
            if (!flush) {
                const SubmittedItem* it = &r3d->items[i];
                if (it->mesh != (m_idx + 1u) || !it->has_motion || !it->visible_camera) continue;
                if (it->render_bucket != 0 && it->render_bucket != 1) continue;
                batch.inst[pairs * 2u] = it->gpu;
                batch.inst[pairs * 2u + 1u] = it->prev_gpu;
                pairs++;
                flush = (pairs == max_pairs);
            }
            if (flush && pairs > 0u) {
                SageGpuBuffer ubo_b = acquire_batch_ubo(r3d);
                if (ubo_b == SAGE_GPU_INVALID_HANDLE ||
                    sage_gpu_buffer_upload(r3d->gpu, ubo_b, 0u, &batch,
                                           pairs * 2u * sizeof(SageR3DInstanceGpu)) != SAGE_OK ||
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 1u, ubo_b) != SAGE_OK ||
                    sage_gpu_cmd_bind_vertex_buffer(r3d->gpu, ms->vb, 0u) != SAGE_OK ||
                    sage_gpu_cmd_bind_index_buffer(r3d->gpu, ms->ib, 0u, SAGE_GPU_INDEX_UINT32) != SAGE_OK ||
                    sage_gpu_cmd_draw_indexed(r3d->gpu, ms->index_count, pairs, 0u, 0, 0u) != SAGE_OK) {
                    return SAGE_ERR_RENDER;
                }
                r3d->stats.draw_calls++;
                *out_drawn += pairs;
                pairs = 0u;
            }
        }
    }
    return SAGE_OK;
}

/* Applies a clip-space sub-pixel offset: clip.xy += jitter_ndc * clip.w. */
static void r3d_jitter_view_proj(const SageMat4* vp, float jx_ndc, float jy_ndc, SageMat4* out) {
    int c;
    *out = *vp;
    for (c = 0; c < 4; ++c) {
        out->m[c * 4 + 0] += jx_ndc * vp->m[c * 4 + 3];
        out->m[c * 4 + 1] += jy_ndc * vp->m[c * 4 + 3];
    }
}

/* =========================================================================
 * M21 Render Quality Profiles: apply at frame boundary, reserve, dynres
 * =========================================================================*/
static SageSssTier r3d_resolve_sss_tier(const SageRender3D* r3d, uint32_t req) {
    if (req == (uint32_t)SAGE_SSS_TIER_MOBILE_ONTILE) return SAGE_SSS_TIER_MOBILE_ONTILE;
    if (req == (uint32_t)SAGE_SSS_TIER_DESKTOP_SEPARABLE) {
        return r3d->has_sss_pipelines ? SAGE_SSS_TIER_DESKTOP_SEPARABLE : SAGE_SSS_TIER_MOBILE_ONTILE;
    }
    return (r3d->has_sss_pipelines && !r3d_is_mobile_tbdr_gpu(r3d->gpu_info.device_name))
               ? SAGE_SSS_TIER_DESKTOP_SEPARABLE
               : SAGE_SSS_TIER_MOBILE_ONTILE;
}

static SageResult r3d_create_depth_sampled(SageRender3D* r3d, int32_t size, SageGpuTexture* out) {
    SageGpuTextureDesc td;
    memset(&td, 0, sizeof(td));
    td.width = (uint32_t)size;
    td.height = (uint32_t)size;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    return sage_gpu_texture_create(r3d->gpu, &td, out);
}

/* Grows (never shrinks) the targets a profile needs. *reallocated is set when
 * an existing texture had to be replaced, which costs a device idle on Vulkan. */
static SageResult r3d_grow_targets(SageRender3D* r3d,
                                   uint32_t far_size,
                                   uint32_t near_size,
                                   uint32_t sky_tier,
                                   uint32_t trans_tier,
                                   int* reallocated) {
    SageGpuTexture t;
    if (r3d->is_ink) return SAGE_OK;
    if ((int32_t)far_size > r3d->shadow_far_alloc) {
        if (r3d_create_depth_sampled(r3d, (int32_t)far_size, &t) != SAGE_OK) return SAGE_ERR_RENDER;
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_shadow);
        r3d->tex_shadow = t;
        r3d->shadow_far_alloc = (int32_t)far_size;
        r3d->cfg.shadow_map_size = (int32_t)far_size;
        *reallocated = 1;
    }
    if ((int32_t)near_size > r3d->shadow_near_alloc) {
        if (r3d_create_depth_sampled(r3d, (int32_t)near_size, &t) != SAGE_OK) return SAGE_ERR_RENDER;
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_shadow_near);
        r3d->tex_shadow_near = t;
        r3d->shadow_near_alloc = (int32_t)near_size;
        r3d->near_shadow_size = (int32_t)near_size;
        *reallocated = 1;
    }
    if (sky_tier > r3d->sky_alloc_tier) {
        SageGpuTextureDesc td;
        int32_t w = r3d_tier_dim(r3d->cfg.width, sky_tier);
        int32_t h = r3d_tier_dim(r3d->cfg.height, sky_tier);
        memset(&td, 0, sizeof(td));
        td.width = (uint32_t)w;
        td.height = (uint32_t)h;
        td.mip_levels = 1u;
        td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
        if (sage_gpu_texture_create(r3d->gpu, &td, &t) != SAGE_OK) return SAGE_ERR_RENDER;
        sage_gpu_texture_destroy(r3d->gpu, r3d->tex_sky_quarter);
        r3d->tex_sky_quarter = t;
        r3d->sky_alloc_tier = sky_tier;
        r3d->sky_alloc_w = w;
        r3d->sky_alloc_h = h;
        *reallocated = 1;
    }
    if (trans_tier > r3d->trans_alloc_tier) {
        r3d->trans_alloc_tier = trans_tier;
        r3d->trans_alloc_w = r3d_tier_dim(r3d->cfg.width, trans_tier);
        r3d->trans_alloc_h = r3d_tier_dim(r3d->cfg.height, trans_tier);
        if (r3d->tex_trans_bg != SAGE_GPU_INVALID_HANDLE) {
            /* Recreated at the new tier by ensure_trans_targets(). */
            sage_gpu_texture_destroy(r3d->gpu, r3d->tex_trans_bg);
            r3d->tex_trans_bg = SAGE_GPU_INVALID_HANDLE;
            *reallocated = 1;
            if (ensure_trans_targets(r3d) != SAGE_OK) return SAGE_ERR_RENDER;
        }
    }
    return SAGE_OK;
}

static uint64_t r3d_tex_bytes(SageGpuTexture t, int32_t w, int32_t h, uint32_t bpp) {
    if (t == SAGE_GPU_INVALID_HANDLE || w <= 0 || h <= 0) return 0u;
    return (uint64_t)w * (uint64_t)h * bpp;
}

static uint64_t r3d_allocated_target_bytes(const SageRender3D* r3d) {
    int32_t w = r3d->cfg.width, h = r3d->cfg.height;
    uint64_t b = 0u;
    b += r3d_tex_bytes(r3d->tex_hdr_color, w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_hdr_depth, w, h, 4u);
    b += r3d_tex_bytes(r3d->tex_out_rgba8, w, h, 4u);
    b += r3d_tex_bytes(r3d->tex_sky_quarter, r3d->sky_alloc_w, r3d->sky_alloc_h, 8u);
    b += r3d_tex_bytes(r3d->tex_shadow, r3d->shadow_far_alloc, r3d->shadow_far_alloc, 4u);
    b += r3d_tex_bytes(r3d->tex_shadow_near, r3d->shadow_near_alloc, r3d->shadow_near_alloc, 4u);
    b += r3d_tex_bytes(r3d->tex_hdr_depth_stored, w, h, 4u);
    b += r3d_tex_bytes(r3d->tex_trans_bg, r3d->trans_alloc_w, r3d->trans_alloc_h, 8u);
    b += r3d_tex_bytes(r3d->tex_sss_ping, w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_hdr_volumetric, w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_taa_hist[0], w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_taa_hist[1], w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_motion, w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_dof, w, h, 8u);
    b += r3d_tex_bytes(r3d->tex_mblur, w, h, 8u);
    return b;
}

static int32_t r3d_scaled_dim(int32_t full, float scale) {
    int32_t v = (int32_t)((float)full * scale + 0.5f);
    if (v < 1) v = 1;
    if (v > full) v = full;
    return v;
}

/* Frame boundary: promote the pending profile, grow targets, pick the internal resolution. */
static void r3d_begin_quality_frame(SageRender3D* r3d) {
    SageR3dQualityProfile* q = &r3d->q_active;
    int reallocated = 0;
    float scale;
    if (r3d->q_pending) {
        SageR3dQualityProfile prev = r3d->q_active;
        r3d->q_pending = 0;
        if (memcmp(&prev, &r3d->q_requested, sizeof(prev)) != 0) {
            r3d->q_active = r3d->q_requested;
            r3d->stats.quality_switches++;
            if (!prev.dynamic_resolution && q->dynamic_resolution) {
                sage_r3d_dynres_reset(&r3d->dynres, q);
            } else if (q->dynamic_resolution) {
                /* Keep the controller's history across dynres profiles; clamp into the new range. */
                if (r3d->dynres.scale < q->dynres_min_scale) r3d->dynres.scale = q->dynres_min_scale;
                if (r3d->dynres.scale > q->dynres_max_scale) r3d->dynres.scale = q->dynres_max_scale;
            }
        }
    }
    r3d->sss_tier_req = (SageSssTier)q->sss_tier;
    r3d->prepass_on = (q->depth_prepass < 0)
                          ? (r3d_is_tbdr_hsr_gpu(r3d->gpu_info.device_name) ? 0 : 1)
                          : (q->depth_prepass ? 1 : 0);
    if (r3d_grow_targets(r3d,
                         q->shadow_cascades >= 1u ? q->shadow_far_size : 0u,
                         q->shadow_cascades >= 2u ? q->shadow_near_size : 0u,
                         q->clouds,
                         q->transmission,
                         &reallocated) != SAGE_OK) {
        /* Out of memory: fall back to what is allocated (clamped in the passes). */
        reallocated = 1;
    }
    /* M22: temporal resolve this frame? (needs shaders, a GPU backend and its targets) */
    r3d->taa_on_frame = 0;
    if (q->temporal_aa && r3d->has_taa_pipelines && !r3d->is_ink) {
        int per_obj = (q->motion_vectors == (uint32_t)SAGE_R3D_MOTION_PER_OBJECT) && r3d->has_velocity_pipelines;
        int had = r3d->tex_taa_hist[0] != SAGE_GPU_INVALID_HANDLE && r3d->tex_taa_hist[1] != SAGE_GPU_INVALID_HANDLE &&
                  r3d->tex_hdr_depth_stored != SAGE_GPU_INVALID_HANDLE &&
                  (!per_obj || r3d->tex_motion != SAGE_GPU_INVALID_HANDLE);
        if (ensure_taa_targets(r3d, per_obj) == SAGE_OK) {
            r3d->taa_on_frame = 1;
            if (!had) reallocated = 1;
        }
    }
    if (!r3d->taa_on_frame || !r3d->taa_was_on || r3d->taa_reset_req || !r3d->has_prev_view_proj) {
        r3d->taa_history_valid = 0;
    }
    /* A camera cut (explicit reset or the first frame) has no meaningful
     * previous-view motion: motion blur must not streak across the cut. */
    r3d->cine_reset_frame = (r3d->taa_reset_req || !r3d->has_prev_view_proj) ? 1 : 0;
    /* M23: cinematic post stages for this frame. DoF needs an aperture on the
     * physical camera; motion blur reconstructs the temporally resolved frame,
     * so it requires the resolve to run. */
    r3d->dof_on_frame = 0;
    r3d->mb_on_frame = 0;
    {
        int want_dof = q->depth_of_field != (uint32_t)SAGE_R3D_RES_OFF && r3d->has_dof_pipelines &&
                       r3d->camera.f_stop > 1e-3f;
        int want_mb = q->motion_blur && r3d->has_mblur_pipelines && r3d->taa_on_frame;
        if (want_dof || want_mb) {
            int had = (!want_dof || r3d->tex_dof != SAGE_GPU_INVALID_HANDLE) &&
                      (!want_mb || r3d->tex_mblur != SAGE_GPU_INVALID_HANDLE);
            if (ensure_cine_targets(r3d, want_dof, want_mb) == SAGE_OK) {
                r3d->dof_on_frame = want_dof;
                r3d->mb_on_frame = want_mb;
                if (!had) reallocated = 1;
            }
        }
    }
    if (reallocated) r3d->stats.quality_reallocations++;

    scale = q->dynamic_resolution ? r3d->dynres.scale : q->render_scale;
    r3d->stats.dynres_suspended = 0;
    if (r3d->volumetric_fn && scale < 1.0f) {
        /* M20 volumetric callbacks render at full target size. */
        scale = 1.0f;
        r3d->stats.dynres_suspended = 1;
    }
    if (r3d->is_ink || !(scale > 0.0f)) scale = 1.0f;
    r3d->render_w = r3d_scaled_dim(r3d->cfg.width, scale);
    r3d->render_h = r3d_scaled_dim(r3d->cfg.height, scale);

    /* M22 jitter (Halton 2,3 over a cycle sized for the upscale ratio). */
    r3d->jitter_px[0] = 0.0f;
    r3d->jitter_px[1] = 0.0f;
    if (r3d->taa_on_frame) {
        float rs = r3d->cfg.width > 0 ? (float)r3d->render_w / (float)r3d->cfg.width : 1.0f;
        uint32_t jitter_index = r3d->frame_seed >= 0 ? (uint32_t)r3d->frame_seed : r3d->taa_frame;
        sage_r3d_taa_jitter(jitter_index, sage_r3d_taa_phase_count(rs), r3d->jitter_px);
    } else if (r3d->subpix_enabled && !r3d->is_ink) {
        r3d->jitter_px[0] = r3d->subpix_px[0];
        r3d->jitter_px[1] = r3d->subpix_px[1];
    }
    r3d->jitter_uv[0] = r3d->jitter_px[0] / (float)(r3d->render_w > 0 ? r3d->render_w : 1);
    r3d->jitter_uv[1] = r3d->jitter_px[1] / (float)(r3d->render_h > 0 ? r3d->render_h : 1);
}

static void r3d_end_quality_frame(SageRender3D* r3d) {
    const SageR3dQualityProfile* q = &r3d->q_active;
    r3d->stats.render_width = r3d->render_w;
    r3d->stats.render_height = r3d->render_h;
    r3d->stats.render_scale = r3d->cfg.width > 0 ? (float)r3d->render_w / (float)r3d->cfg.width : 1.0f;
    r3d->stats.quality_preset = q->preset;
    r3d->stats.quality_target_bytes = r3d_allocated_target_bytes(r3d);
    if (q->dynamic_resolution && !r3d->stats.dynres_suspended && !r3d->is_ink) {
        (void)sage_r3d_dynres_update(&r3d->dynres, q, r3d->stats.gpu_time_ms);
    }
}

SageResult sage_r3d_set_quality_profile(SageRender3D* r3d, const SageR3dQualityProfile* profile) {
    SageR3dQualityProfile v;
    if (!r3d || !profile) return SAGE_ERR_ARGUMENT;
    if (sage_r3d_quality_validate(profile, &v, NULL) != SAGE_OK) return SAGE_ERR_ARGUMENT;
    r3d->q_requested = v;
    r3d->q_pending = 1;
    return SAGE_OK;
}

SageResult sage_r3d_set_quality_preset(SageRender3D* r3d, SageR3dQualityPreset preset) {
    SageR3dQualityProfile p;
    if (sage_r3d_quality_preset(preset, &p) != SAGE_OK) return SAGE_ERR_ARGUMENT;
    return sage_r3d_set_quality_profile(r3d, &p);
}

void sage_r3d_get_quality_profile(const SageRender3D* r3d, SageR3dQualityProfile* out_profile) {
    if (!r3d || !out_profile) return;
    *out_profile = r3d->q_requested;
}

void sage_r3d_get_active_quality_profile(const SageRender3D* r3d, SageR3dQualityProfile* out_profile) {
    if (!r3d || !out_profile) return;
    *out_profile = r3d->q_active;
}

SageResult sage_r3d_reserve_quality_profiles(SageRender3D* r3d,
                                             const SageR3dQualityProfile* profiles,
                                             uint32_t count) {
    uint32_t i, far_size = 0u, near_size = 0u, sky_tier = 0u, trans_tier = 0u;
    int need_sss = 0, need_trans = 0, need_taa = 0, need_motion = 0, reallocated = 0;
    int need_dof = 0, need_mb = 0;
    uint64_t extra = 0u;
    int32_t w, h;
    if (!r3d || (!profiles && count > 0u)) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i <= count; ++i) {
        SageR3dQualityProfile v;
        /* Entry `count` is the profile the renderer is already set to use. */
        const SageR3dQualityProfile* src = (i < count) ? &profiles[i] : &r3d->q_requested;
        if (sage_r3d_quality_validate(src, &v, NULL) != SAGE_OK) return SAGE_ERR_ARGUMENT;
        if (v.shadow_cascades >= 1u && v.shadow_far_size > far_size) far_size = v.shadow_far_size;
        if (v.shadow_cascades >= 2u && v.shadow_near_size > near_size) near_size = v.shadow_near_size;
        if (v.clouds > sky_tier) sky_tier = v.clouds;
        if (v.transmission > trans_tier) trans_tier = v.transmission;
        if (v.transmission != SAGE_R3D_RES_OFF && r3d->has_trans_pipelines) need_trans = 1;
        if (r3d_resolve_sss_tier(r3d, v.sss_tier) == SAGE_SSS_TIER_DESKTOP_SEPARABLE) need_sss = 1;
        if (v.temporal_aa && r3d->has_taa_pipelines) {
            need_taa = 1;
            if (v.motion_vectors == (uint32_t)SAGE_R3D_MOTION_PER_OBJECT && r3d->has_velocity_pipelines) need_motion = 1;
        }
        if (v.depth_of_field != 0u && r3d->has_dof_pipelines) need_dof = 1;
        if (v.motion_blur && v.temporal_aa && r3d->has_mblur_pipelines) need_mb = 1;
    }
    if (r3d->is_ink) return SAGE_OK;

    /* Budget check before allocating anything. */
    w = r3d->cfg.width;
    h = r3d->cfg.height;
    if ((int32_t)far_size > r3d->shadow_far_alloc) extra += (uint64_t)far_size * far_size * 4u;
    if ((int32_t)near_size > r3d->shadow_near_alloc) extra += (uint64_t)near_size * near_size * 4u;
    if (sky_tier > r3d->sky_alloc_tier) {
        extra += (uint64_t)r3d_tier_dim(w, sky_tier) * (uint64_t)r3d_tier_dim(h, sky_tier) * 8u;
    }
    if (need_trans) {
        uint32_t t = trans_tier > r3d->trans_alloc_tier ? trans_tier : r3d->trans_alloc_tier;
        if (r3d->tex_trans_bg == SAGE_GPU_INVALID_HANDLE || trans_tier > r3d->trans_alloc_tier) {
            extra += (uint64_t)r3d_tier_dim(w, t) * (uint64_t)r3d_tier_dim(h, t) * 8u;
        }
    }
    if ((need_trans || need_sss || need_taa || need_dof || need_mb) &&
        r3d->tex_hdr_depth_stored == SAGE_GPU_INVALID_HANDLE) {
        extra += (uint64_t)w * (uint64_t)h * 4u;
    }
    if (need_taa && r3d->tex_taa_hist[0] == SAGE_GPU_INVALID_HANDLE) extra += (uint64_t)w * (uint64_t)h * 8u;
    if (need_taa && r3d->tex_taa_hist[1] == SAGE_GPU_INVALID_HANDLE) extra += (uint64_t)w * (uint64_t)h * 8u;
    if (need_motion && r3d->tex_motion == SAGE_GPU_INVALID_HANDLE) extra += (uint64_t)w * (uint64_t)h * 8u;
    if (need_dof && r3d->tex_dof == SAGE_GPU_INVALID_HANDLE) extra += (uint64_t)w * (uint64_t)h * 8u;
    if (need_mb && r3d->tex_mblur == SAGE_GPU_INVALID_HANDLE) extra += (uint64_t)w * (uint64_t)h * 8u;
    if (need_sss && r3d->tex_sss_ping == SAGE_GPU_INVALID_HANDLE) extra += (uint64_t)w * (uint64_t)h * 8u;
    sage_gpu_device_info(r3d->gpu, &r3d->gpu_info);
    if (r3d->gpu_info.memory_budget_bytes > 0u &&
        r3d->gpu_info.memory_budget_bytes != SAGE_GPU_MEMORY_BUDGET_UNLIMITED &&
        r3d->gpu_info.memory_used_bytes + extra > r3d->gpu_info.memory_budget_bytes) {
        return SAGE_ERR_LIMIT;
    }

    if (r3d_grow_targets(r3d, far_size, near_size, sky_tier, trans_tier, &reallocated) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (need_trans && ensure_trans_targets(r3d) != SAGE_OK) return SAGE_ERR_RENDER;
    if (need_sss && ensure_sss_targets(r3d) != SAGE_OK) return SAGE_ERR_RENDER;
    if (need_taa && ensure_taa_targets(r3d, need_motion) != SAGE_OK) return SAGE_ERR_RENDER;
    if ((need_dof || need_mb) && ensure_cine_targets(r3d, need_dof, need_mb) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    r3d->stats.quality_target_bytes = r3d_allocated_target_bytes(r3d);
    return SAGE_OK;
}

static SageResult sage_r3d_render_internal(SageRender3D* r3d, int manage_frame) {
    SageR3DFrameUbo fubo;
    SageGpuRenderPassBegin rpb;
    SageR3DPostPush ppc;
    float to_sun[3];
    uint32_t i;
    SageGpuTexture out_tex;
    SageGpuTexture post_source;
    int32_t out_w;
    int32_t out_h;
    int taa_ran = 0;
    int taa_hist_in_valid = 0;
    uint32_t motion_drawn = 0u;
    float post_uv_x = 1.0f;
    float post_uv_y = 1.0f;

    if (!r3d || !r3d->gpu) return SAGE_ERR_ARGUMENT;
    r3d->batch_cursor = 0u;
    r3d_begin_quality_frame(r3d);
    r3d->stats.taa_active = 0;
    r3d->stats.taa_upscaling = 0;
    r3d->stats.taa_history_valid = 0;
    r3d->stats.motion_objects = 0u;
    r3d->stats.dof_active = 0;
    r3d->stats.motion_blur_active = 0;
    r3d->stats.dof_coc_scale_px = 0.0f;
    r3d->stats.render_passes = 0u;
    r3d->stats.jitter_px[0] = r3d->jitter_px[0];
    r3d->stats.jitter_px[1] = r3d->jitter_px[1];
    out_tex = r3d->external_out_rgba8 ? r3d->external_out_rgba8 : r3d->tex_out_rgba8;
    out_w = (r3d->external_out_rgba8 && r3d->external_out_w > 0) ? r3d->external_out_w : r3d->cfg.width;
    out_h = (r3d->external_out_rgba8 && r3d->external_out_h > 0) ? r3d->external_out_h : r3d->cfg.height;
    post_source = r3d->tex_hdr_color;

    if (r3d->is_ink) {
        if (r3d->pipe_post && r3d->rp_post) {
            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_post;
            rpb.use_swapchain = r3d->cfg.use_swapchain;
            rpb.swapchain = r3d->target_swapchain;
            rpb.color_texture_count = r3d->cfg.use_swapchain ? 0u : 1u;
            rpb.color_textures[0] = out_tex;
            rpb.width = out_w;
            rpb.height = out_h;
            rpb.color_clears[0].color[3] = 1.0f;
            if ((!manage_frame || sage_gpu_frame_begin(r3d->gpu) == SAGE_OK) &&
                r3d_begin_pass(r3d, &rpb) == SAGE_OK &&
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_post) == SAGE_OK &&
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) == SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                r3d->stats.draw_calls = 1u;
            }
        }
        sage_gpu_device_info(r3d->gpu, &r3d->gpu_info);
        r3d->stats.gpu_time_ms = r3d->gpu_info.last_gpu_time_ms;
        r3d->stats.vram_used_bytes = r3d->gpu_info.memory_used_bytes;
        r3d->stats.vram_budget_bytes = r3d->gpu_info.memory_budget_bytes;
        r3d->stats.vram_warning_exceeded = r3d->gpu_info.warning_budget_exceeded;
        r3d->stats.active_point_lights = r3d->point_light_count;
        /* Camera history for sage_r3d_get_temporal_view() (no TAA on Ink). */
        r3d->frame_prev_view_proj = r3d->has_prev_view_proj ? r3d->prev_view_proj : r3d->view_proj;
        r3d->frame_prev_camera = r3d->has_prev_view_proj ? r3d->prev_camera : r3d->camera;
        r3d->prev_view_proj = r3d->view_proj;
        r3d->prev_camera = r3d->camera;
        r3d->has_prev_view_proj = 1;
        r3d->taa_was_on = 0;
        r3d_end_quality_frame(r3d);
        return SAGE_OK;
    }

    /* Populate Frame UBO */
    memset(&fubo, 0, sizeof(fubo));
    {
        SageMat4 vpj;
        r3d_jitter_view_proj(&r3d->view_proj, 2.0f * r3d->jitter_uv[0], 2.0f * r3d->jitter_uv[1], &vpj);
        memcpy(fubo.view_proj, vpj.m, sizeof(fubo.view_proj));
    }
    memcpy(fubo.light_vp, r3d->light_vp.m, sizeof(fubo.light_vp));
    fubo.camera_pos[0] = r3d->camera.position[0];
    fubo.camera_pos[1] = r3d->camera.position[1];
    fubo.camera_pos[2] = r3d->camera.position[2];
    fubo.camera_pos[3] = (r3d->q_active.shadow_cascades >= 1u && r3d->sun.cast_shadows) ? 1.0f : 0.0f;

    to_sun[0] = -r3d->sun.direction[0];
    to_sun[1] = -r3d->sun.direction[1];
    to_sun[2] = -r3d->sun.direction[2];
    v3_norm(to_sun);
    fubo.sun_dir_bias[0] = to_sun[0];
    fubo.sun_dir_bias[1] = to_sun[1];
    fubo.sun_dir_bias[2] = to_sun[2];
    fubo.sun_dir_bias[3] = r3d->sun.shadow_bias > 0.0f ? r3d->sun.shadow_bias : 0.0025f;

    fubo.sun_color_int[0] = r3d->sun.color[0];
    fubo.sun_color_int[1] = r3d->sun.color[1];
    fubo.sun_color_int[2] = r3d->sun.color[2];
    fubo.sun_color_int[3] = r3d->sun.intensity;

    fubo.sky_zenith[0] = r3d->sky_zenith[0];
    fubo.sky_zenith[1] = r3d->sky_zenith[1];
    fubo.sky_zenith[2] = r3d->sky_zenith[2];
    fubo.sky_zenith[3] = (float)r3d->point_light_count;

    fubo.sky_horizon[0] = r3d->sky_horizon[0];
    fubo.sky_horizon[1] = r3d->sky_horizon[1];
    fubo.sky_horizon[2] = r3d->sky_horizon[2];
    fubo.sky_horizon[3] = 1.0f / (float)(r3d->shadow_far_alloc > 0 ? r3d->shadow_far_alloc : 1024);

    fubo.ground_color[0] = r3d->ground_color[0];
    fubo.ground_color[1] = r3d->ground_color[1];
    fubo.ground_color[2] = r3d->ground_color[2];
    fubo.ground_color[3] = r3d->is_vulkan ? 0.0f : 1.0f;

    for (i = 0u; i < r3d->point_light_count; ++i) {
        fubo.lights[i].pos_radius[0] = r3d->point_lights[i].position[0];
        fubo.lights[i].pos_radius[1] = r3d->point_lights[i].position[1];
        fubo.lights[i].pos_radius[2] = r3d->point_lights[i].position[2];
        fubo.lights[i].pos_radius[3] = r3d->point_lights[i].radius;
        fubo.lights[i].color_int[0] = r3d->point_lights[i].color[0];
        fubo.lights[i].color_int[1] = r3d->point_lights[i].color[1];
        fubo.lights[i].color_int[2] = r3d->point_lights[i].color[2];
        fubo.lights[i].color_int[3] = r3d->point_lights[i].intensity;
    }

    /* Populate M5 atmosphere, cloud ground shadows, lightning & aerial fog */
    {
        const SageWeatherState* ws = r3d->sky ? sage_sky_state(r3d->sky) : NULL;
        if (ws) {
            fubo.sky_zenith[0]   = ws->sky_zenith[0];
            fubo.sky_zenith[1]   = ws->sky_zenith[1];
            fubo.sky_zenith[2]   = ws->sky_zenith[2];
            fubo.sky_horizon[0]  = ws->sky_horizon[0];
            fubo.sky_horizon[1]  = ws->sky_horizon[1];
            fubo.sky_horizon[2]  = ws->sky_horizon[2];
            fubo.ground_color[0] = ws->ground_albedo[0];
            fubo.ground_color[1] = ws->ground_albedo[1];
            fubo.ground_color[2] = ws->ground_albedo[2];

            fubo.fog_color_density[0] = ws->fog_color[0];
            fubo.fog_color_density[1] = ws->fog_color[1];
            fubo.fog_color_density[2] = ws->fog_color[2];
            fubo.fog_color_density[3] = ws->fog_density;

            fubo.cloud_shadow_params[0] = ws->cloud_offset_m[0];
            fubo.cloud_shadow_params[1] = ws->cloud_offset_m[1];
            fubo.cloud_shadow_params[2] = ws->cloud_coverage;
            fubo.cloud_shadow_params[3] = ws->cloud_shadow_strength;

            fubo.lightning_pos_flash[0] = ws->lightning_pos[0];
            fubo.lightning_pos_flash[1] = ws->lightning_pos[1];
            fubo.lightning_pos_flash[2] = ws->lightning_pos[2];
            fubo.lightning_pos_flash[3] = ws->lightning_flash;

            fubo.lightning_col_storm[0] = ws->lightning_color[0];
            fubo.lightning_col_storm[1] = ws->lightning_color[1];
            fubo.lightning_col_storm[2] = ws->lightning_color[2];
            fubo.lightning_col_storm[3] = ws->wetness;

            if (r3d->has_sky_pipelines) {
                SageSkyGpuUbo subo;
                float fwd[3], right[3], up[3];
                float fov_rad = sage_camera_fov_y_deg(&r3d->camera) * (SAGE_R3D_PI / 180.0f);
                float aspect = (r3d->cfg.height > 0) ? ((float)r3d->cfg.width / (float)r3d->cfg.height) : (16.0f / 9.0f);

                memset(&subo, 0, sizeof(subo));
                fwd[0] = r3d->camera.target[0] - r3d->camera.position[0];
                fwd[1] = r3d->camera.target[1] - r3d->camera.position[1];
                fwd[2] = r3d->camera.target[2] - r3d->camera.position[2];
                v3_norm(fwd);
                v3_cross(fwd, r3d->camera.up, right);
                v3_norm(right);
                v3_cross(right, fwd, up);
                v3_norm(up);

                memcpy(subo.cam_pos_fov, r3d->camera.position, sizeof(float) * 3u);
                subo.cam_pos_fov[3] = tanf(fov_rad * 0.5f);
                memcpy(subo.cam_right_aspect, right, sizeof(float) * 3u);
                subo.cam_right_aspect[3] = aspect;
                memcpy(subo.cam_up_time, up, sizeof(float) * 3u);
                subo.cam_up_time[3] = ws->elapsed_seconds;
                memcpy(subo.cam_fwd_frame, fwd, sizeof(float) * 3u);
                subo.cam_fwd_frame[3] = (float)((r3d->frame_seed >= 0 ? (uint32_t)r3d->frame_seed
                                                                     : r3d->frame_counter) & 1023u);

                memcpy(subo.sun_dir_int, ws->sun_dir, sizeof(float) * 3u);
                subo.sun_dir_int[3] = ws->sun_intensity;
                memcpy(subo.moon_dir_int, ws->moon_dir, sizeof(float) * 3u);
                subo.moon_dir_int[3] = ws->moon_intensity;
                memcpy(subo.sun_col_stars, ws->sun_color, sizeof(float) * 3u);
                subo.sun_col_stars[3] = ws->stars_intensity;
                memcpy(subo.sky_zenith_cov, ws->sky_zenith, sizeof(float) * 3u);
                subo.sky_zenith_cov[3] = ws->cloud_coverage;
                memcpy(subo.sky_horizon_dens, ws->sky_horizon, sizeof(float) * 3u);
                subo.sky_horizon_dens[3] = ws->cloud_density;
                memcpy(subo.ground_silver, ws->ground_albedo, sizeof(float) * 3u);
                subo.ground_silver[3] = ws->cloud_silver_lining;
                memcpy(subo.fog_col_dens, ws->fog_color, sizeof(float) * 3u);
                subo.fog_col_dens[3] = ws->fog_density;
                subo.cloud_layer[0] = ws->cloud_base_m;
                subo.cloud_layer[1] = ws->cloud_top_m;
                subo.cloud_layer[2] = ws->cloud_offset_m[0];
                subo.cloud_layer[3] = ws->cloud_offset_m[1];
                memcpy(subo.lightning_pos_fl, ws->lightning_pos, sizeof(float) * 3u);
                subo.lightning_pos_fl[3] = ws->lightning_flash;
                memcpy(subo.lightning_col_sd, ws->lightning_color, sizeof(float) * 3u);
                subo.lightning_col_sd[3] = (float)(ws->lightning_seed & 4095u) * 0.017f;
                subo.atmos_params[0] = ws->mie_density;
                subo.atmos_params[1] = ws->mie_anisotropy;
                subo.atmos_params[2] = ws->storm_intensity;
                subo.atmos_params[3] = ws->ozone_density;
                memcpy(subo.moon_col_pad, ws->moon_color, sizeof(float) * 3u);
                subo.moon_col_pad[3] = (r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE) ? r3d->env_intensity : 0.0f;

                if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_sky, 0u, &subo, sizeof(subo)) != SAGE_OK) {
                    return SAGE_ERR_RENDER;
                }
            }
            r3d->elapsed_seconds = ws->elapsed_seconds;
        } else {
            r3d->elapsed_seconds += 0.016f;
        }
    }
    r3d->frame_counter++;

    memcpy(fubo.light_vp_near, r3d->light_vp_near.m, sizeof(fubo.light_vp_near));
    fubo.env_params[0] = (r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE) ? r3d->env_intensity : 0.0f;
    fubo.env_params[1] = r3d->elapsed_seconds;
    fubo.env_params[2] = (r3d->q_active.shadow_cascades >= 2u)
                             ? 1.0f / (float)(r3d->shadow_near_alloc > 0 ? r3d->shadow_near_alloc : 1024)
                             : 0.0f; /* 0 disables the near cascade in the shader */
    fubo.env_params[3] = r3d->env_max_mip;
    fubo.ibl_params[0] = r3d->has_env_irr ? 1.0f : 0.0f;
    fubo.ibl_params[1] = r3d->has_bsdf_lut ? 1.0f : 0.0f;
    fubo.ibl_params[2] = 1.0f / (float)(r3d->render_w > 0 ? r3d->render_w : 960);
    fubo.ibl_params[3] = 1.0f / (float)(r3d->render_h > 0 ? r3d->render_h : 540);
    /* M24 indirect lighting: relight the baked probe volume against this
     * frame's sky/sun and select the local reflection probe by camera box. */
    {
        int probe_on = r3d->has_probe_volume && r3d->probe_count > 0u &&
                       r3d->probe_oct > 0u && r3d->q_active.probe_gi != 0u;
        int refl_on = r3d->has_reflection_probe && r3d->q_active.probe_gi != 0u;
        r3d->stats.probe_count = r3d->has_probe_volume ? r3d->probe_count : 0u;
        r3d->stats.probe_gi_active = probe_on ? 1 : 0;
        if (probe_on) {
            float R[3][3];
            float sun_to[3] = { -r3d->sun.direction[0], -r3d->sun.direction[1], -r3d->sun.direction[2] };
            fubo.probe_grid[0] = (float)r3d->probe_dim[0];
            fubo.probe_grid[1] = (float)r3d->probe_dim[1];
            fubo.probe_grid[2] = (float)r3d->probe_dim[2];
            fubo.probe_grid[3] = (float)r3d->probe_oct;
            fubo.probe_origin[0] = r3d->probe_origin[0];
            fubo.probe_origin[1] = r3d->probe_origin[1];
            fubo.probe_origin[2] = r3d->probe_origin[2];
            fubo.probe_origin[3] = 1.0f;
            fubo.probe_spacing[0] = r3d->probe_spacing[0];
            fubo.probe_spacing[1] = r3d->probe_spacing[1];
            fubo.probe_spacing[2] = r3d->probe_spacing[2];
            fubo.probe_spacing[3] = 0.0f;
            for (int k = 0; k < 3; ++k) {
                float sky_cur = 0.5f * (r3d->sky_zenith[k] + r3d->sky_horizon[k]);
                float sky_ref = 0.5f * (r3d->probe_bake_sky_zenith[k] + r3d->probe_bake_sky_horizon[k]);
                float sun_cur = r3d->sun.color[k] * (r3d->sun.intensity > 0.0f ? r3d->sun.intensity : 1.0f);
                float sun_ref = r3d->probe_bake_sun_color[k];
                float ss = sky_ref > 1e-6f ? sky_cur / sky_ref : 1.0f;
                float us = sun_ref > 1e-6f ? sun_cur / sun_ref : 1.0f;
                fubo.probe_sky_scale[k] = ss < 0.0f ? 0.0f : (ss > 16.0f ? 16.0f : ss);
                fubo.probe_sun_scale[k] = us < 0.0f ? 0.0f : (us > 64.0f ? 64.0f : us);
            }
            if (!(sun_to[0] * sun_to[0] + sun_to[1] * sun_to[1] + sun_to[2] * sun_to[2] > 1e-12f)) {
                sun_to[0] = 0.0f; sun_to[1] = 1.0f; sun_to[2] = 0.0f;
            }
            r3d_probe_shortest_arc(r3d->probe_bake_sun_direction, sun_to, R);
            fubo.probe_sun_rot0[0] = R[0][0]; fubo.probe_sun_rot0[1] = R[1][0]; fubo.probe_sun_rot0[2] = R[2][0];
            fubo.probe_sun_rot1[0] = R[0][1]; fubo.probe_sun_rot1[1] = R[1][1]; fubo.probe_sun_rot1[2] = R[2][1];
            fubo.probe_sun_rot2[0] = R[0][2]; fubo.probe_sun_rot2[1] = R[1][2]; fubo.probe_sun_rot2[2] = R[2][2];
        }
        if (refl_on) {
            float d2 = 0.0f;
            for (int k = 0; k < 3; ++k) {
                float v = r3d->camera.position[k];
                if (v < r3d->refl_box_min[k]) {
                    float d = r3d->refl_box_min[k] - v;
                    d2 += d * d;
                } else if (v > r3d->refl_box_max[k]) {
                    float d = v - r3d->refl_box_max[k];
                    d2 += d * d;
                }
            }
            {
                float w = 1.0f - sqrtf(d2) / 2.0f;
                if (w < 0.0f) w = 0.0f;
                if (w > 1.0f) w = 1.0f;
                fubo.probe_refl_min[0] = r3d->refl_box_min[0];
                fubo.probe_refl_min[1] = r3d->refl_box_min[1];
                fubo.probe_refl_min[2] = r3d->refl_box_min[2];
                fubo.probe_refl_min[3] = 1.0f;
                fubo.probe_refl_max[0] = r3d->refl_box_max[0];
                fubo.probe_refl_max[1] = r3d->refl_box_max[1];
                fubo.probe_refl_max[2] = r3d->refl_box_max[2];
                fubo.probe_refl_max[3] = r3d->refl_intensity;
                fubo.probe_refl_capture[0] = r3d->refl_capture[0];
                fubo.probe_refl_capture[1] = r3d->refl_capture[1];
                fubo.probe_refl_capture[2] = r3d->refl_capture[2];
                fubo.probe_refl_capture[3] = w;
            }
        }
        r3d->stats.reflection_probe_active =
            (refl_on && fubo.probe_refl_capture[3] > 0.001f) ? 1 : 0;
    }
    {
        const SageR3dQualityProfile* q = &r3d->q_active;
        int32_t far_draw = (int32_t)q->shadow_far_size < r3d->shadow_far_alloc ? (int32_t)q->shadow_far_size : r3d->shadow_far_alloc;
        int32_t near_draw = (int32_t)q->shadow_near_size < r3d->shadow_near_alloc ? (int32_t)q->shadow_near_size : r3d->shadow_near_alloc;
        int32_t tw = r3d_tier_dim(r3d->render_w, q->transmission);
        int32_t th = r3d_tier_dim(r3d->render_h, q->transmission);
        fubo.quality0[0] = (float)q->shadow_pcf_radius;
        fubo.quality0[1] = r3d->shadow_far_alloc > 0 ? (float)far_draw / (float)r3d->shadow_far_alloc : 1.0f;
        fubo.quality0[2] = r3d->shadow_near_alloc > 0 ? (float)near_draw / (float)r3d->shadow_near_alloc : 1.0f;
        fubo.quality1[0] = (float)r3d->render_w / (float)(r3d->cfg.width > 0 ? r3d->cfg.width : 1);
        fubo.quality1[1] = (float)r3d->render_h / (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);
        if (r3d->trans_alloc_w > 0 && r3d->trans_alloc_h > 0) {
            fubo.quality1[2] = (float)(tw < r3d->trans_alloc_w ? tw : r3d->trans_alloc_w) / (float)r3d->trans_alloc_w;
            fubo.quality1[3] = (float)(th < r3d->trans_alloc_h ? th : r3d->trans_alloc_h) / (float)r3d->trans_alloc_h;
        } else {
            fubo.quality1[2] = 1.0f;
            fubo.quality1[3] = 1.0f;
        }
    }
    fubo.fog_extinction[0] = r3d->fog_extinction[0];
    fubo.fog_extinction[1] = r3d->fog_extinction[1];
    fubo.fog_extinction[2] = r3d->fog_extinction[2];
    fubo.fog_extinction[3] = 0.0f;
    fubo.fol_fade[0] = r3d->foliage_fade[0];
    fubo.fol_fade[1] = r3d->foliage_fade[1];
    fubo.fol_fade[2] = 0.0f;
    fubo.fol_fade[3] = 0.0f;

    /* M25: bin decals and upload their data before any pass is recorded. */
    if (r3d_decal_prepare(r3d, &fubo) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_frame, 0u, &fubo, sizeof(fubo)) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (r3d->frame_mat_count > 0u) {
        if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_materials, 0u, r3d->frame_mat_table,
                                   (uint64_t)r3d->frame_mat_count * sizeof(SageMaterialGpu)) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
    }
    {
        SageR3DFrameUbo fubo_near = fubo;
        memcpy(fubo_near.light_vp, r3d->light_vp_near.m, sizeof(fubo_near.light_vp));
        if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_frame_near, 0u, &fubo_near, sizeof(fubo_near)) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
    }
    if (r3d->debug_vert_count > 0u) {
        if (sage_gpu_buffer_upload(r3d->gpu, r3d->vb_debug, 0u, r3d->debug_verts,
                                   (uint64_t)r3d->debug_vert_count * sizeof(SageR3DDebugVert)) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }
    }

    if (manage_frame) {
        if (sage_gpu_frame_begin(r3d->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
    }

    /* Pass 0 (M5): Quarter-Res Volumetric Sky, Clouds & Branching Storm Lightning */
    if (r3d->sky && r3d->has_sky_pipelines && r3d->q_active.clouds != SAGE_R3D_RES_OFF) {
        int32_t qw = r3d_tier_dim(r3d->render_w, r3d->q_active.clouds);
        int32_t qh = r3d_tier_dim(r3d->render_h, r3d->q_active.clouds);
        if (qw > r3d->sky_alloc_w) qw = r3d->sky_alloc_w;
        if (qh > r3d->sky_alloc_h) qh = r3d->sky_alloc_h;
        memset(&rpb, 0, sizeof(rpb));
        rpb.render_pass = r3d->rp_sky_vol;
        rpb.color_texture_count = 1u;
        rpb.color_textures[0] = r3d->tex_sky_quarter;
        rpb.width = qw;
        rpb.height = qh;
        if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
            sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_sky_vol) != SAGE_OK ||
            sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_sky) != SAGE_OK ||
            sage_gpu_cmd_bind_texture(r3d->gpu, 1u, r3d->tex_noise_atlas, r3d->samp_repeat) != SAGE_OK ||
            sage_gpu_cmd_bind_texture(r3d->gpu, 2u, r3d->tex_cloud_map, r3d->samp_repeat) != SAGE_OK ||
            sage_gpu_cmd_bind_texture(r3d->gpu, 3u,
                                      r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE ? r3d->tex_env_hdr : r3d->tex_env_fallback,
                                      r3d->samp_linear) != SAGE_OK ||
            sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
            sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
            if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
            return SAGE_ERR_RENDER;
        }
        r3d->stats.draw_calls++;
    }

    /* Pass 1A + 1B: 2-Cascade Sun Shadow Maps (Far + Crisp Near Cascade) */
    if (r3d->q_active.shadow_cascades >= 1u && r3d->sun.cast_shadows) {
        int32_t far_draw = (int32_t)r3d->q_active.shadow_far_size < r3d->shadow_far_alloc
                               ? (int32_t)r3d->q_active.shadow_far_size : r3d->shadow_far_alloc;
        int32_t near_draw = (int32_t)r3d->q_active.shadow_near_size < r3d->shadow_near_alloc
                                ? (int32_t)r3d->q_active.shadow_near_size : r3d->shadow_near_alloc;
        memset(&rpb, 0, sizeof(rpb));
        rpb.render_pass = r3d->rp_shadow;
        rpb.depth_texture = r3d->tex_shadow;
        rpb.depth_clear.depth = 1.0f;
        rpb.width = far_draw;
        rpb.height = far_draw;
        if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
            sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_shadow) != SAGE_OK ||
            sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
            draw_batched_meshes(r3d, 1, -1, -1) != SAGE_OK ||
            sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
            if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
            return SAGE_ERR_RENDER;
        }
        rpb.depth_texture = r3d->tex_shadow_near;
        rpb.width = near_draw;
        rpb.height = near_draw;
        if (r3d->q_active.shadow_cascades >= 2u &&
            (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
            sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_shadow) != SAGE_OK ||
            sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame_near) != SAGE_OK ||
            draw_batched_meshes(r3d, 2, -1, -1) != SAGE_OK ||
            sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK)) {
            if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
            return SAGE_ERR_RENDER;
        }
    }

    /* Pre-scan visible camera buckets so non-transmissive / non-SSSS frames keep zero-overhead TBDR transient depth */
    {
        int has_cutout = 0;
        int has_translucent = 0;
        int has_transmissive = 0;
        int has_sss = 0;
        int use_trans_pass = 0;
        int use_ssss = 0;
        int need_stored_depth = 0;
        int use_volumetric = r3d->volumetric_fn != NULL;
        SageGpuTexture env_tex = (r3d->tex_env_hdr != SAGE_GPU_INVALID_HANDLE) ? r3d->tex_env_hdr : r3d->tex_env_fallback;
        SageGpuTexture irr_tex = (r3d->tex_env_irr != SAGE_GPU_INVALID_HANDLE) ? r3d->tex_env_irr : r3d->tex_env_fallback;
        SageGpuTexture lut_tex = (r3d->tex_bsdf_lut != SAGE_GPU_INVALID_HANDLE) ? r3d->tex_bsdf_lut : r3d->tex_env_fallback;
        SageGpuTexture sss_lut_tex = (r3d->tex_sss_lut != SAGE_GPU_INVALID_HANDLE) ? r3d->tex_sss_lut : r3d->tex_env_fallback;

        for (i = 0u; i < r3d->item_count; ++i) {
            if (!r3d->items[i].visible_camera) continue;
            if (r3d->items[i].render_bucket == 1) has_cutout = 1;
            else if (r3d->items[i].render_bucket == 2) has_translucent = 1;
            else if (r3d->items[i].render_bucket == 3) has_transmissive = 1;
            else if (r3d->items[i].render_bucket == 0 && r3d->items[i].has_sss) has_sss = 1;
        }
        if (has_transmissive && r3d->has_trans_pipelines &&
            r3d->q_active.transmission != SAGE_R3D_RES_OFF && ensure_trans_targets(r3d) == SAGE_OK) {
            use_trans_pass = 1;
        }
        if (has_sss &&
            sage_r3d_get_sss_tier(r3d) == SAGE_SSS_TIER_DESKTOP_SEPARABLE &&
            r3d->has_sss_pipelines &&
            ensure_sss_targets(r3d) == SAGE_OK) {
            use_ssss = 1;
        }
        if (use_volumetric && ensure_volumetric_targets(r3d) != SAGE_OK) {
            use_volumetric = 0;
        }
        need_stored_depth = (use_trans_pass || use_ssss || use_volumetric || r3d->taa_on_frame ||
                             r3d->dof_on_frame || r3d->mb_on_frame);

        /* Prepare Jimenez (2015) separable Christensen-Burley kernel UBOs for H & V passes */
        if (use_ssss) {
            SageSssKernelTap ktaps[11];
            SageMaterialDesc kdesc = r3d->has_active_sss_desc ? r3d->active_sss_desc
                                                              : sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
            SageR3DSssUbo su;
            float aspect = (r3d->cfg.height > 0) ? ((float)r3d->cfg.width / (float)r3d->cfg.height) : (16.0f / 9.0f);
            float fov_rad = sage_camera_fov_y_deg(&r3d->camera) * (SAGE_R3D_PI / 180.0f);
            float world_to_uv = 0.5f / tanf(0.5f * fov_rad);
            uint32_t k;

            memset(&su, 0, sizeof(su));
            if (sage_bssrdf_bake_separable_kernel(&kdesc, 11u, ktaps) != SAGE_OK) {
                kdesc = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
                (void)sage_bssrdf_bake_separable_kernel(&kdesc, 11u, ktaps);
            }
            su.params0[0] = 1.0f / (aspect > 0.1f ? aspect : 1.0f);
            su.params0[1] = 0.0f;
            su.params0[2] = world_to_uv;
            su.params0[3] = 24.0f; /* Depth-discontinuity rejection slope (1/m) */
            su.params1[0] = r3d->camera.near_plane > 0.01f ? r3d->camera.near_plane : 0.15f;
            su.params1[1] = r3d->camera.far_plane > 1.0f ? r3d->camera.far_plane : 120.0f;
            su.params1[2] = r3d->is_vulkan ? 0.0f : 1.0f;
            su.params1[3] = 11.0f;
            su.params2[0] = (float)r3d->render_w / (float)(r3d->cfg.width > 0 ? r3d->cfg.width : 1);
            su.params2[1] = (float)r3d->render_h / (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);
            for (k = 0u; k < 11u; ++k) {
                su.taps[k][0] = ktaps[k].weight[0];
                su.taps[k][1] = ktaps[k].weight[1];
                su.taps[k][2] = ktaps[k].weight[2];
                su.taps[k][3] = ktaps[k].offset_m;
            }
            if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_sss_h, 0u, &su, sizeof(su)) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            su.params0[0] = 0.0f;
            su.params0[1] = 1.0f;
            if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_sss_v, 0u, &su, sizeof(su)) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* Pass 2: TBDR Render Pass — Depth Pre-Pass -> Opaque PBR -> Cutout -> Sky (-> Translucent if !use_ssss) */
        memset(&rpb, 0, sizeof(rpb));
        rpb.render_pass = need_stored_depth ? r3d->rp_hdr_store_depth : r3d->rp_hdr;
        rpb.color_texture_count = 1u;
        rpb.color_textures[0] = r3d->tex_hdr_color;
        rpb.depth_texture = need_stored_depth ? r3d->tex_hdr_depth_stored : r3d->tex_hdr_depth;
        rpb.color_clears[0].color[0] = r3d->sky_horizon[0];
        rpb.color_clears[0].color[1] = r3d->sky_horizon[1];
        rpb.color_clears[0].color[2] = r3d->sky_horizon[2];
        rpb.color_clears[0].color[3] = 0.0f; /* Alpha = 0 marks non-SSS pixels */
        rpb.depth_clear.depth = 1.0f;
        rpb.width = r3d->render_w;
        rpb.height = r3d->render_h;

        if (r3d_begin_pass(r3d, &rpb) != SAGE_OK) {
            if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
            return SAGE_ERR_RENDER;
        }

        /* 2A: On-Tile Depth-Only Pre-Pass (VK_COLOR_COMPONENT_FLAG_BITS_NONE) for Opaque Geometry */
        if (r3d->prepass_on && r3d->pipe_depth_prepass != SAGE_GPU_INVALID_HANDLE) {
            if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_depth_prepass) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                draw_batched_meshes(r3d, 3, 0, -1) != SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* 2B: Opaque PBR Pass (NO discard + layout(early_fragment_tests) -> 100% Early-Z rejection!) */
        {
            SageGpuPipeline opaque_pipe = (r3d->prepass_on && r3d->pipe_pbr_prepass != SAGE_GPU_INVALID_HANDLE)
                                              ? r3d->pipe_pbr_prepass
                                              : r3d->pipe_pbr;
            if (sage_gpu_cmd_bind_pipeline(r3d->gpu, opaque_pipe) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 11u, sss_lut_tex, r3d->samp_linear) != SAGE_OK ||
                r3d_bind_probe_textures(r3d) != SAGE_OK ||
                draw_batched_meshes(r3d, 0, 0, use_ssss ? 0 : -1) != SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* 2B-SSS (Desktop Separable Tier): Render SSS items diffuse-only (specular deferred to Pass 2J!) */
        if (use_ssss) {
            if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_pbr_sss_diff) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 11u, sss_lut_tex, r3d->samp_linear) != SAGE_OK ||
                r3d_bind_probe_textures(r3d) != SAGE_OK ||
                draw_batched_meshes(r3d, 0, 0, 1) != SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* 2C: Alpha-Cutout PBR Pass (foliage/lace; Early-Z culled behind all opaque surfaces) */
        if (has_cutout) {
            if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_pbr_cutout) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 11u, sss_lut_tex, r3d->samp_linear) != SAGE_OK ||
                r3d_bind_probe_textures(r3d) != SAGE_OK ||
                draw_batched_meshes(r3d, 0, 1, -1) != SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* 2D: Depth-Tested Sky Backdrop (z=1.0 LEQUAL -> Early-Z skips 100% of covered interior pixels!) */
        if (r3d->sky && r3d->has_sky_pipelines && r3d->q_active.clouds != SAGE_R3D_RES_OFF) {
            float comp_pc[4];
            int32_t qw = r3d_tier_dim(r3d->render_w, r3d->q_active.clouds);
            int32_t qh = r3d_tier_dim(r3d->render_h, r3d->q_active.clouds);
            int32_t aw = r3d->sky_alloc_w > 0 ? r3d->sky_alloc_w : qw;
            int32_t ah = r3d->sky_alloc_h > 0 ? r3d->sky_alloc_h : qh;
            if (qw > aw) qw = aw;
            if (qh > ah) qh = ah;
            comp_pc[0] = 1.0f / (float)aw;
            comp_pc[1] = 1.0f / (float)ah;
            comp_pc[2] = (float)qw / (float)aw;
            comp_pc[3] = (float)qh / (float)ah;
            if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_sky_comp) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 0u, r3d->tex_sky_quarter, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_push_constants(r3d->gpu, comp_pc, sizeof(comp_pc)) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;
        }

        /* On non-SSSS frames, keep translucent & debug lines in the single TBDR pass! */
        if (!use_ssss) {
            if (has_translucent || (has_transmissive && !use_trans_pass)) {
                if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_pbr_translucent) != SAGE_OK ||
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 11u, sss_lut_tex, r3d->samp_linear) != SAGE_OK ||
                    r3d_bind_probe_textures(r3d) != SAGE_OK) {
                    (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
                if (has_translucent && draw_batched_meshes(r3d, 0, 2, -1) != SAGE_OK) {
                    (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
                if (has_transmissive && !use_trans_pass && draw_batched_meshes(r3d, 0, 3, -1) != SAGE_OK) {
                    (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
            }
            if (r3d->debug_vert_count > 0u) {
                if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_debug) == SAGE_OK &&
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) == SAGE_OK &&
                    sage_gpu_cmd_bind_vertex_buffer(r3d->gpu, r3d->vb_debug, 0u) == SAGE_OK) {
                    (void)sage_gpu_cmd_draw(r3d->gpu, r3d->debug_vert_count, 1u, 0u, 0u);
                    r3d->stats.draw_calls++;
                }
            }
        }
        if (sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
            if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
            return SAGE_ERR_RENDER;
        }

        /* Pass 2H + 2I + 2J (M17 Desktop Separable SSSS): H Blur -> V Blur -> Additive Crisp Specular */
        if (use_ssss) {
            /* Pass 2H: Horizontal Christensen-Burley separable blur (tex_hdr_color -> tex_sss_ping) */
            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_blur;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_sss_ping;
            rpb.width = r3d->render_w;
            rpb.height = r3d->render_h;
            if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_ssss) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_sss_h) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 1u, r3d->tex_hdr_color, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 2u, r3d->tex_hdr_depth_stored, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;

            /* Pass 2I: Vertical Christensen-Burley separable blur (tex_sss_ping -> tex_hdr_color) */
            rpb.color_textures[0] = r3d->tex_hdr_color;
            if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_ssss) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_sss_v) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 1u, r3d->tex_sss_ping, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 2u, r3d->tex_hdr_depth_stored, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;

            /* Pass 2J: Additive ONE+ONE razor-sharp specular + coat + sheen + translucent + debug lines */
            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_hdr_trans;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_hdr_color;
            rpb.depth_texture = r3d->tex_hdr_depth_stored;
            rpb.width = r3d->render_w;
            rpb.height = r3d->render_h;
            if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_pbr_sss_spec) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 11u, sss_lut_tex, r3d->samp_linear) != SAGE_OK ||
                r3d_bind_probe_textures(r3d) != SAGE_OK ||
                draw_batched_meshes(r3d, 0, 0, 1) != SAGE_OK) {
                (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            if (has_translucent || (has_transmissive && !use_trans_pass)) {
                if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_pbr_translucent) != SAGE_OK ||
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                    sage_gpu_cmd_bind_texture(r3d->gpu, 11u, sss_lut_tex, r3d->samp_linear) != SAGE_OK ||
                    r3d_bind_probe_textures(r3d) != SAGE_OK) {
                    (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
                if (has_translucent && draw_batched_meshes(r3d, 0, 2, -1) != SAGE_OK) {
                    (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
                if (has_transmissive && !use_trans_pass && draw_batched_meshes(r3d, 0, 3, -1) != SAGE_OK) {
                    (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
            }
            if (r3d->debug_vert_count > 0u) {
                if (sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_debug) == SAGE_OK &&
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) == SAGE_OK &&
                    sage_gpu_cmd_bind_vertex_buffer(r3d->gpu, r3d->vb_debug, 0u) == SAGE_OK) {
                    (void)sage_gpu_cmd_draw(r3d->gpu, r3d->debug_vert_count, 1u, 0u, 0u);
                    r3d->stats.draw_calls++;
                }
            }
            if (sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* Pass 2F + 2G (M16 BTDF Transmission): Half-Res Kawase Blur -> Refractive Glass/Water/Diamond Pass */
        if (use_trans_pass) {
            int32_t bw = r3d_tier_dim(r3d->render_w, r3d->q_active.transmission);
            int32_t bh = r3d_tier_dim(r3d->render_h, r3d->q_active.transmission);
            SageR3DBlurPush bpc;
            if (bw > r3d->trans_alloc_w) bw = r3d->trans_alloc_w;
            if (bh > r3d->trans_alloc_h) bh = r3d->trans_alloc_h;
            memset(&bpc, 0, sizeof(bpc));
            bpc.inv_x = 1.0f / (float)bw;
            bpc.inv_y = 1.0f / (float)bh;
            bpc.spread = 1.35f;
            bpc.src_uv_x = (float)r3d->render_w / (float)(r3d->cfg.width > 0 ? r3d->cfg.width : 1);
            bpc.src_uv_y = (float)r3d->render_h / (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);

            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_blur;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_trans_bg;
            rpb.width = bw;
            rpb.height = bh;
            if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_blur) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 0u, r3d->tex_hdr_color, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_push_constants(r3d->gpu, &bpc, sizeof(bpc)) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;

            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_hdr_trans;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_hdr_color;
            rpb.depth_texture = r3d->tex_hdr_depth_stored;
            rpb.width = r3d->render_w;
            rpb.height = r3d->render_h;
            if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_pbr_transmissive) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_frame) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 2u, r3d->ubo_materials) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 7u, env_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 8u, r3d->tex_shadow_near, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 9u, irr_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 10u, lut_tex, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 11u, r3d->tex_trans_bg, r3d->samp_linear) != SAGE_OK ||
                r3d_bind_probe_textures(r3d) != SAGE_OK ||
                draw_batched_meshes(r3d, 0, 3, -1) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
        }

        /* Pass 2K (M20): depth-aware liquid & volume composite into an HDR ping target. */
        if (use_volumetric && r3d->volumetric_fn) {
            SageR3DVolumetricView vv;
            float fwd[3], right[3], up[3], sun[3];
            float fwd_len, sun_len;
            memset(&vv, 0, sizeof(vv));
            for (i = 0; i < 3; ++i)
                fwd[i] = r3d->camera.target[i] - r3d->camera.position[i];
            fwd_len = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
            if (fwd_len > 1e-6f) {
                for (i = 0; i < 3; ++i) fwd[i] /= fwd_len;
            } else {
                fwd[2] = -1.0f;
            }
            v3_cross(fwd, r3d->camera.up, right);
            v3_norm(right);
            if (right[0] * right[0] + right[1] * right[1] + right[2] * right[2] < 1e-8f) {
                right[0] = 1.0f; right[1] = 0.0f; right[2] = 0.0f;
            }
            v3_cross(right, fwd, up);
            v3_norm(up);
            for (i = 0; i < 3; ++i) sun[i] = r3d->sun.direction[i];
            sun_len = sqrtf(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
            if (sun_len > 1e-6f) {
                for (i = 0; i < 3; ++i) sun[i] /= sun_len;
            } else {
                sun[1] = -1.0f;
            }
            vv.view_proj = r3d->view_proj;
            memcpy(vv.camera_position, r3d->camera.position, sizeof(vv.camera_position));
            memcpy(vv.camera_forward, fwd, sizeof(vv.camera_forward));
            memcpy(vv.camera_right, right, sizeof(vv.camera_right));
            memcpy(vv.camera_up, up, sizeof(vv.camera_up));
            vv.near_plane = r3d->camera.near_plane > 0.01f ? r3d->camera.near_plane : 0.15f;
            vv.far_plane = r3d->camera.far_plane > 1.0f ? r3d->camera.far_plane : 250.0f;
            vv.fov_y_radians = sage_camera_fov_y_deg(&r3d->camera) * (SAGE_R3D_PI / 180.0f);
            vv.aspect = (r3d->cfg.height > 0)
                            ? (float)r3d->cfg.width / (float)r3d->cfg.height
                            : (16.0f / 9.0f);
            memcpy(vv.sun_direction, sun, sizeof(vv.sun_direction));
            memcpy(vv.sun_color, r3d->sun.color, sizeof(vv.sun_color));
            vv.sun_intensity = r3d->sun.intensity;
            memcpy(vv.sky_zenith, r3d->sky_zenith, sizeof(vv.sky_zenith));
            memcpy(vv.sky_horizon, r3d->sky_horizon, sizeof(vv.sky_horizon));
            vv.exposure = r3d->post.exposure * sage_camera_exposure_multiplier(&r3d->camera);
            vv.time_seconds = r3d->elapsed_seconds;
            vv.width = r3d->cfg.width;
            vv.height = r3d->cfg.height;
            if (r3d->volumetric_fn(r3d->gpu, r3d->tex_hdr_color,
                                   r3d->tex_hdr_depth_stored, r3d->tex_hdr_volumetric,
                                   &vv, r3d->volumetric_ud) == SAGE_OK) {
                post_source = r3d->tex_hdr_volumetric;
                r3d->stats.draw_calls++;
            }
        }

        /* Pass 2L (M22): per-object motion vectors, then the TAA / TAAU resolve. */
        if (r3d->taa_on_frame) {
            SageR3DTaaUbo tu;
            SageMat4 inv_vp, reproj;
            int per_obj = r3d->q_active.motion_vectors == (uint32_t)SAGE_R3D_MOTION_PER_OBJECT &&
                          r3d->has_velocity_pipelines && r3d->tex_motion != SAGE_GPU_INVALID_HANDLE &&
                          r3d_count_motion_items(r3d) > 0u;
            int hist_out = 1 - r3d->taa_hist_idx;
            float rs_x = (post_source == r3d->tex_hdr_volumetric) ? (float)r3d->cfg.width : (float)r3d->render_w;
            float rs_y = (post_source == r3d->tex_hdr_volumetric) ? (float)r3d->cfg.height : (float)r3d->render_h;

            if (per_obj) {
                SageR3DVelocityUbo vu;
                SageMat4 vpj;
                r3d_jitter_view_proj(&r3d->view_proj, 2.0f * r3d->jitter_uv[0], 2.0f * r3d->jitter_uv[1], &vpj);
                memcpy(vu.view_proj_jittered, vpj.m, sizeof(vu.view_proj_jittered));
                memcpy(vu.view_proj, r3d->view_proj.m, sizeof(vu.view_proj));
                memcpy(vu.prev_view_proj, r3d->has_prev_view_proj ? r3d->prev_view_proj.m : r3d->view_proj.m,
                       sizeof(vu.prev_view_proj));
                memset(&rpb, 0, sizeof(rpb));
                rpb.render_pass = r3d->rp_velocity;
                rpb.color_texture_count = 1u;
                rpb.color_textures[0] = r3d->tex_motion;
                rpb.depth_texture = r3d->tex_hdr_depth;
                rpb.depth_clear.depth = 1.0f;
                rpb.width = r3d->render_w;
                rpb.height = r3d->render_h;
                if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_velocity, 0u, &vu, sizeof(vu)) != SAGE_OK ||
                    r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                    sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_velocity) != SAGE_OK ||
                    sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_velocity) != SAGE_OK ||
                    draw_motion_items(r3d, &motion_drawn) != SAGE_OK ||
                    sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                    if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                    return SAGE_ERR_RENDER;
                }
            }

            memset(&tu, 0, sizeof(tu));
            if (!r3d->has_prev_view_proj || !sage_mat4_inverse(&r3d->view_proj, &inv_vp)) {
                sage_mat4_identity(&reproj);
                r3d->taa_history_valid = 0;
            } else {
                sage_mat4_mul(&r3d->prev_view_proj, &inv_vp, &reproj);
            }
            taa_hist_in_valid = r3d->taa_history_valid;
            memcpy(tu.reproject, reproj.m, sizeof(tu.reproject));
            tu.p0[0] = rs_x;
            tu.p0[1] = rs_y;
            tu.p0[2] = (float)r3d->cfg.width;
            tu.p0[3] = (float)r3d->cfg.height;
            tu.p1[0] = r3d->jitter_uv[0];
            tu.p1[1] = r3d->jitter_uv[1];
            /* Same planes as the projection built in sage_r3d_begin_scene(). */
            tu.p1[2] = r3d->camera.near_plane;
            tu.p1[3] = r3d->camera.far_plane;
            tu.p2[0] = r3d->is_vulkan ? 0.0f : 1.0f;
            tu.p2[1] = taa_hist_in_valid ? 1.0f : 0.0f;
            tu.p2[2] = (per_obj && motion_drawn > 0u) ? 1.0f : 0.0f;
            tu.p2[3] = (r3d->post.exposure > 0.0f ? r3d->post.exposure : 1.0f) *
                       sage_camera_exposure_multiplier(&r3d->camera);

            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_taa;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_taa_hist[hist_out];
            rpb.width = r3d->cfg.width;
            rpb.height = r3d->cfg.height;
            if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_taa, 0u, &tu, sizeof(tu)) != SAGE_OK ||
                r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_taa) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_taa) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 1u, post_source, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 2u, r3d->tex_hdr_depth_stored, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u, r3d->tex_taa_hist[r3d->taa_hist_idx], r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 4u,
                                          (per_obj && motion_drawn > 0u) ? r3d->tex_motion : r3d->tex_white,
                                          r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;
            post_source = r3d->tex_taa_hist[hist_out];
            taa_ran = 1;
        }
    }

    /* Pass 2M/2N (M23): motion-blur reconstruction on the resolved frame, then
     * the depth-of-field gather. Both chain into the combined post pass. */
    {
        float src_scale_x = 1.0f, src_scale_y = 1.0f;
        if (!taa_ran && post_source != r3d->tex_hdr_volumetric) {
            src_scale_x = (float)r3d->render_w / (float)(r3d->cfg.width > 0 ? r3d->cfg.width : 1);
            src_scale_y = (float)r3d->render_h / (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);
        }
        if (r3d->mb_on_frame && r3d->tex_mblur != SAGE_GPU_INVALID_HANDLE) {
            SageR3DMotionBlurUbo mu;
            SageMat4 inv_vp, reproj;
            int mb_motion = r3d->q_active.motion_vectors == (uint32_t)SAGE_R3D_MOTION_PER_OBJECT &&
                            r3d->has_velocity_pipelines && r3d->tex_motion != SAGE_GPU_INVALID_HANDLE &&
                            r3d_count_motion_items(r3d) > 0u;
            float max_blur = (float)r3d->cfg.height * 0.044f;
            if (max_blur < 8.0f) max_blur = 8.0f;
            if (max_blur > 64.0f) max_blur = 64.0f;
            memset(&mu, 0, sizeof(mu));
            if (r3d->cine_reset_frame || !sage_mat4_inverse(&r3d->view_proj, &inv_vp)) {
                sage_mat4_identity(&reproj);
            } else {
                sage_mat4_mul(&r3d->prev_view_proj, &inv_vp, &reproj);
            }
            memcpy(mu.reproj, reproj.m, sizeof(mu.reproj));
            mu.p0[0] = (float)r3d->cfg.width;
            mu.p0[1] = (float)r3d->cfg.height;
            mu.p0[2] = (float)r3d->render_w;
            mu.p0[3] = (float)r3d->render_h;
            mu.p1[0] = r3d->camera.near_plane > 0.01f ? r3d->camera.near_plane : 0.15f;
            mu.p1[1] = r3d->camera.far_plane > 1.0f ? r3d->camera.far_plane : 250.0f;
            mu.p1[2] = r3d->is_vulkan ? 0.0f : 1.0f;
            mu.p1[3] = sage_camera_shutter_scale(&r3d->camera);
            mu.p2[0] = max_blur;
            mu.p2[1] = (float)((r3d->frame_seed >= 0 ? (uint32_t)r3d->frame_seed : r3d->frame_counter) & 1023u);
            mu.p2[2] = mb_motion ? 1.0f : 0.0f;
            mu.p3[0] = src_scale_x;
            mu.p3[1] = src_scale_y;
            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_mblur;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_mblur;
            rpb.width = r3d->cfg.width;
            rpb.height = r3d->cfg.height;
            if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_mblur, 0u, &mu, sizeof(mu)) != SAGE_OK ||
                r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_mblur) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_mblur) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 1u, post_source, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 2u, r3d->tex_hdr_depth_stored, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 3u,
                                          mb_motion ? r3d->tex_motion : r3d->tex_white,
                                          r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;
            r3d->stats.motion_blur_active = 1;
            post_source = r3d->tex_mblur;
            src_scale_x = 1.0f;
            src_scale_y = 1.0f;
        }
        if (r3d->dof_on_frame && r3d->tex_dof != SAGE_GPU_INVALID_HANDLE) {
            SageR3DDofUbo du;
            int32_t dw = r3d_tier_dim(r3d->cfg.width, r3d->q_active.depth_of_field);
            int32_t dh = r3d_tier_dim(r3d->cfg.height, r3d->q_active.depth_of_field);
            float sensor_h = r3d->camera.sensor_height_mm > 1e-3f ? r3d->camera.sensor_height_mm : 24.0f;
            float focal_mm = r3d->camera.focal_length_mm;
            float max_radius = 24.0f * (float)dh / (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);
            if (!(focal_mm > 1e-3f)) {
                float fov = sage_camera_fov_y_deg(&r3d->camera) * (SAGE_R3D_PI / 180.0f);
                focal_mm = sensor_h * 0.5f / tanf(fov * 0.5f);
            }
            memset(&du, 0, sizeof(du));
            du.p0[0] = src_scale_x * (float)(r3d->cfg.width > 0 ? r3d->cfg.width : 1);
            du.p0[1] = src_scale_y * (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);
            du.p0[2] = (float)dw;
            du.p0[3] = (float)dh;
            du.p1[0] = src_scale_x;
            du.p1[1] = src_scale_y;
            du.p1[2] = (float)r3d->render_w;
            du.p1[3] = (float)r3d->render_h;
            du.p2[0] = r3d->camera.near_plane > 0.01f ? r3d->camera.near_plane : 0.15f;
            du.p2[1] = r3d->camera.far_plane > 1.0f ? r3d->camera.far_plane : 250.0f;
            du.p2[2] = r3d->is_vulkan ? 0.0f : 1.0f;
            du.p2[3] = max_radius;
            du.p3[0] = r3d->focus_distance_m > 1e-3f ? r3d->focus_distance_m : 1.0f;
            du.p3[1] = focal_mm / r3d->camera.f_stop;
            du.p3[2] = focal_mm;
            du.p3[3] = sensor_h;
            memset(&rpb, 0, sizeof(rpb));
            rpb.render_pass = r3d->rp_dof;
            rpb.color_texture_count = 1u;
            rpb.color_textures[0] = r3d->tex_dof;
            rpb.width = dw;
            rpb.height = dh;
            if (sage_gpu_buffer_upload(r3d->gpu, r3d->ubo_dof, 0u, &du, sizeof(du)) != SAGE_OK ||
                r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
                sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_dof) != SAGE_OK ||
                sage_gpu_cmd_bind_uniform_buffer(r3d->gpu, 0u, r3d->ubo_dof) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 1u, post_source, r3d->samp_linear) != SAGE_OK ||
                sage_gpu_cmd_bind_texture(r3d->gpu, 2u, r3d->tex_hdr_depth_stored, r3d->samp_shadow) != SAGE_OK ||
                sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
                sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
                if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
                return SAGE_ERR_RENDER;
            }
            r3d->stats.draw_calls++;
            r3d->stats.dof_active = 1;
            r3d->stats.dof_coc_scale_px =
                sage_camera_coc_px(&r3d->camera, r3d->focus_distance_m * 2.0f, dh);
            post_source = r3d->tex_dof;
            src_scale_x = (float)dw / (float)(r3d->cfg.width > 0 ? r3d->cfg.width : 1);
            src_scale_y = (float)dh / (float)(r3d->cfg.height > 0 ? r3d->cfg.height : 1);
        }
        post_uv_x = src_scale_x;
        post_uv_y = src_scale_y;
    }

    /* Pass 3: Single-Pass Combined HDR Post-Processing (Bloom + ACES/AgX + Grading + sRGB) */
    memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = r3d->rp_post;
    rpb.use_swapchain = r3d->cfg.use_swapchain;
    rpb.swapchain = r3d->target_swapchain;
    rpb.color_texture_count = r3d->cfg.use_swapchain ? 0u : 1u;
    rpb.color_textures[0] = out_tex;
    rpb.width = out_w;
    rpb.height = out_h;

    memset(&ppc, 0, sizeof(ppc));
    ppc.res_x = (float)out_w;
    ppc.res_y = (float)out_h;
    ppc.exposure = r3d->post.exposure;
    ppc.bloom_threshold = r3d->post.bloom_threshold;
    ppc.bloom_strength = (r3d->cfg.enable_hdr_post && r3d->q_active.bloom) ? r3d->post.bloom_strength : 0.0f;
    ppc.saturation = r3d->post.saturation;
    ppc.vignette = r3d->post.vignette;
    ppc.tonemap_mode = (r3d->post.tonemap == SAGE_TONEMAP_AGX) ? 1.0f : 0.0f;
    ppc.flip_v = 0.0f;
    /* Keep HDR depth strictly TRANSIENT / STORE_OP_DONT_CARE on TBDR GPUs (zero VRAM depth writeback!) */
    ppc.ssao_strength = 0.0f;
    ppc.near_plane = r3d->camera.near_plane > 0.01f ? r3d->camera.near_plane : 0.15f;
    ppc.far_plane = r3d->camera.far_plane > 1.0f ? r3d->camera.far_plane : 250.0f;
    ppc.src_uv_x = post_uv_x;
    ppc.src_uv_y = post_uv_y;
    ppc.sharpen = taa_ran ? r3d->q_active.taa_sharpen : 0.0f;
    /* M23 lens & framing (folded into this pass) and per-shot exposure. */
    ppc.exposure = r3d->post.exposure * sage_camera_exposure_multiplier(&r3d->camera);
    ppc.chromatic_aberration =
        r3d->post.chromatic_aberration > 0.0f ? r3d->post.chromatic_aberration : 0.0f;
    ppc.film_grain = r3d->post.film_grain > 0.0f
                         ? (r3d->post.film_grain < 1.0f ? r3d->post.film_grain : 1.0f)
                         : 0.0f;
    ppc.letterbox_aspect = r3d->post.letterbox_aspect > 0.0f ? r3d->post.letterbox_aspect : 0.0f;
    ppc.frame_index = (float)((r3d->frame_seed >= 0 ? (uint32_t)r3d->frame_seed : r3d->frame_counter) & 1023u);
    ppc.stylized_grade = r3d->post.stylized_grade;

    if (r3d_begin_pass(r3d, &rpb) != SAGE_OK ||
        sage_gpu_cmd_bind_pipeline(r3d->gpu, r3d->pipe_post) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r3d->gpu, 0u, post_source, r3d->samp_linear) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r3d->gpu, 1u, r3d->tex_shadow, r3d->samp_shadow) != SAGE_OK ||
        sage_gpu_cmd_push_constants(r3d->gpu, &ppc, sizeof(ppc)) != SAGE_OK ||
        sage_gpu_cmd_draw(r3d->gpu, 3u, 1u, 0u, 0u) != SAGE_OK) {
        (void)sage_gpu_cmd_end_render_pass(r3d->gpu);
        if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
        return SAGE_ERR_RENDER;
    }
    r3d->stats.draw_calls++;

    if (r3d->overlay_fn) {
        (void)r3d->overlay_fn(r3d->gpu, r3d->rp_post, out_w, out_h, r3d->overlay_ud);
    }

    if (sage_gpu_cmd_end_render_pass(r3d->gpu) != SAGE_OK) {
        if (manage_frame) (void)sage_gpu_frame_end(r3d->gpu);
        return SAGE_ERR_RENDER;
    }
    if (manage_frame && sage_gpu_frame_end(r3d->gpu) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    /* M22 temporal bookkeeping: this frame becomes the next frame's history. */
    if (taa_ran) {
        if (!taa_hist_in_valid) r3d->taa_resets++;
        r3d->taa_hist_idx = 1 - r3d->taa_hist_idx;
        r3d->taa_history_valid = 1;
        r3d->taa_frame++;
    } else {
        r3d->taa_history_valid = 0;
    }
    r3d->taa_was_on = taa_ran;
    r3d->taa_reset_req = 0;
    r3d->frame_prev_view_proj = r3d->has_prev_view_proj ? r3d->prev_view_proj : r3d->view_proj;
    r3d->frame_prev_camera = r3d->has_prev_view_proj ? r3d->prev_camera : r3d->camera;
    r3d->prev_view_proj = r3d->view_proj;
    r3d->prev_camera = r3d->camera;
    r3d->has_prev_view_proj = 1;
    r3d->stats.taa_active = taa_ran;
    r3d->stats.taa_upscaling = taa_ran && (r3d->render_w < r3d->cfg.width || r3d->render_h < r3d->cfg.height);
    r3d->stats.taa_history_valid = taa_ran ? taa_hist_in_valid : 0;
    r3d->stats.taa_history_resets = r3d->taa_resets;
    r3d->stats.motion_objects = motion_drawn;

    sage_gpu_device_info(r3d->gpu, &r3d->gpu_info);
    r3d->stats.gpu_time_ms = r3d->gpu_info.last_gpu_time_ms;
    r3d->stats.vram_used_bytes = r3d->gpu_info.memory_used_bytes;
    r3d->stats.vram_budget_bytes = r3d->gpu_info.memory_budget_bytes;
    r3d->stats.vram_warning_exceeded = r3d->gpu_info.warning_budget_exceeded;
    r3d->stats.active_point_lights = r3d->point_light_count;
    r3d_end_quality_frame(r3d);
    return SAGE_OK;
}

SageResult sage_r3d_render(SageRender3D* r3d) {
    return sage_r3d_render_internal(r3d, 1);
}

SageResult sage_r3d_render_in_frame(SageRender3D* r3d) {
    return sage_r3d_render_internal(r3d, 0);
}

SageGpuTexture sage_r3d_output_texture(const SageRender3D* r3d) {
    if (!r3d || r3d->cfg.use_swapchain) return SAGE_GPU_INVALID_HANDLE;
    return r3d->external_out_rgba8 ? r3d->external_out_rgba8 : r3d->tex_out_rgba8;
}

SageGpuTexture sage_r3d_hdr_texture(const SageRender3D* r3d) {
    return r3d ? r3d->tex_hdr_color : SAGE_GPU_INVALID_HANDLE;
}

SageGpuSampler sage_r3d_output_sampler(const SageRender3D* r3d) {
    return r3d ? r3d->samp_linear : SAGE_GPU_INVALID_HANDLE;
}

void sage_r3d_set_output_target(SageRender3D* r3d,
                                SageGpuTexture color_tex,
                                int32_t width,
                                int32_t height) {
    if (!r3d) return;
    r3d->external_out_rgba8 = color_tex;
    r3d->external_out_w = width;
    r3d->external_out_h = height;
}

void sage_r3d_set_swapchain(SageRender3D* r3d, SageGpuSwapchain swapchain) {
    if (!r3d) return;
    r3d->target_swapchain = swapchain;
}

SageResult sage_r3d_readback_rgba8(SageRender3D* r3d,
                                   uint8_t* out_rgba,
                                   int32_t stride_bytes) {
    SageGpuTexture target;
    if (!r3d || r3d->cfg.use_swapchain) return SAGE_ERR_ARGUMENT;
    target = r3d->external_out_rgba8 ? r3d->external_out_rgba8 : r3d->tex_out_rgba8;
    if (!target) return SAGE_ERR_ARGUMENT;
    return sage_gpu_texture_readback_rgba8(r3d->gpu, target, out_rgba, stride_bytes);
}

void sage_r3d_update_residency(SageRender3D* r3d, SageAssetManager* asset_mgr) {
    uint64_t used, budget;
    uint32_t bias = 0u;
    if (!r3d) return;
    sage_gpu_device_info(r3d->gpu, &r3d->gpu_info);
    used = r3d->gpu_info.memory_used_bytes;
    budget = r3d->gpu_info.memory_budget_bytes ? r3d->gpu_info.memory_budget_bytes
                                               : SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    r3d->stats.vram_used_bytes = used;
    r3d->stats.vram_budget_bytes = budget;
    r3d->stats.vram_warning_exceeded = r3d->gpu_info.warning_budget_exceeded;
    r3d->stats.asset_physical_bytes = asset_mgr ? (uint64_t)sage_asset_physical_bytes_resident(asset_mgr) : 0u;

    /* Automatically step SAGETEX1 mip_bias when approaching bounded KUMO budget,
     * unless authoring mode explicitly opts out of automatic mip downgrade. */
    if (!r3d->cfg.disable_mip_bias_downgrade && budget != SAGE_GPU_MEMORY_BUDGET_UNLIMITED) {
        if (used >= (budget / 100u) * 90u) bias = 3u;
        else if (used >= (budget / 100u) * 75u) bias = 2u;
        else if (used >= (budget / 100u) * 60u) bias = 1u;
        else bias = 0u;
    }

    r3d->stats.active_mip_bias = bias;
    if (asset_mgr) {
        sage_asset_set_texture_mip_bias(asset_mgr, bias);
    }
}

/* =========================================================================
 * M22 temporal API
 * =========================================================================*/
static void r3d_fill_instance_transform(SageR3DInstanceGpu* g, const SageTransform* t) {
    memset(g, 0, sizeof(*g));
    g->pos_pad[0] = t->position_m[0];
    g->pos_pad[1] = t->position_m[1];
    g->pos_pad[2] = t->position_m[2];
    g->scale_pad[0] = t->scale[0];
    g->scale_pad[1] = t->scale[1];
    g->scale_pad[2] = t->scale[2];
    g->quat[0] = t->rotation_xyzw[0];
    g->quat[1] = t->rotation_xyzw[1];
    g->quat[2] = t->rotation_xyzw[2];
    g->quat[3] = t->rotation_xyzw[3];
}

SageResult sage_r3d_submit_motion(SageRender3D* r3d, const SageTransform* prev_transform) {
    SubmittedItem* it;
    if (!r3d || !prev_transform || r3d->item_count == 0u) return SAGE_ERR_ARGUMENT;
    it = &r3d->items[r3d->item_count - 1u];
    r3d_fill_instance_transform(&it->prev_gpu, prev_transform);
    it->has_motion = 1;
    return SAGE_OK;
}

void sage_r3d_set_frame_seed(SageRender3D* r3d, int32_t seed) {
    if (!r3d) return;
    r3d->frame_seed = seed;
}

void sage_r3d_reset_temporal_history(SageRender3D* r3d) {
    if (r3d) r3d->taa_reset_req = 1;
}

void sage_r3d_set_subpixel_offset(SageRender3D* r3d, int32_t enabled, float x_px, float y_px) {
    if (!r3d) return;
    r3d->subpix_enabled = enabled ? 1 : 0;
    r3d->subpix_px[0] = enabled ? x_px : 0.0f;
    r3d->subpix_px[1] = enabled ? y_px : 0.0f;
}

void sage_r3d_get_temporal_view(const SageRender3D* r3d, SageR3dTemporalView* out) {
    SageMat4 view, proj, vp;
    float aspect;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!r3d) return;
    out->active = r3d->taa_was_on;
    out->history_valid = r3d->stats.taa_history_valid;
    out->history = r3d->taa_was_on ? r3d->tex_taa_hist[r3d->taa_hist_idx] : SAGE_GPU_INVALID_HANDLE;
    out->motion = (r3d->taa_was_on && r3d->stats.motion_objects > 0u) ? r3d->tex_motion : SAGE_GPU_INVALID_HANDLE;
    out->depth = r3d->tex_hdr_depth_stored;
    out->render_width = r3d->render_w;
    out->render_height = r3d->render_h;
    out->target_width = r3d->cfg.width;
    out->target_height = r3d->cfg.height;
    memcpy(out->view_proj, r3d->view_proj.m, sizeof(out->view_proj));
    memcpy(out->prev_view_proj, r3d->has_prev_view_proj ? r3d->frame_prev_view_proj.m : r3d->view_proj.m,
           sizeof(out->prev_view_proj));
    /* sage_rt reprojects with a GL clip convention (y up, z in [-1,1]). */
    aspect = (r3d->cfg.height > 0) ? ((float)r3d->cfg.width / (float)r3d->cfg.height) : (16.0f / 9.0f);
    {
        const SageCamera3D* c = r3d->has_prev_view_proj ? &r3d->frame_prev_camera : &r3d->camera;
        sage_mat4_look_at(c->position, c->target, c->up, &view);
        sage_mat4_perspective(c->fov_y_degrees * (SAGE_R3D_PI / 180.0f), aspect, c->near_plane, c->far_plane,
                              0, 0, &proj);
        sage_mat4_mul(&proj, &view, &vp);
        memcpy(out->rt_prev_view_proj, vp.m, sizeof(out->rt_prev_view_proj));
    }
    out->jitter_uv[0] = r3d->jitter_uv[0];
    out->jitter_uv[1] = r3d->jitter_uv[1];
    out->frame_index = r3d->taa_frame;
}

void sage_r3d_get_stats(const SageRender3D* r3d, SageRender3DStats* out_stats) {
    if (!r3d || !out_stats) return;
    *out_stats = r3d->stats;
}
