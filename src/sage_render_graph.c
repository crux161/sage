/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_render_graph.h"
#include "sage_gpu_internal.h"
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
static uint64_t graph_nonce_counter;
static uint64_t graph_nonce(void) {
#if defined(_MSC_VER)
    uint64_t n = (uint64_t)_InterlockedIncrement64((volatile __int64 *)&graph_nonce_counter);
#else
    uint64_t n = __atomic_add_fetch(&graph_nonce_counter, UINT64_C(1), __ATOMIC_RELAXED);
#endif
    return n < (UINT64_C(1) << 51) ? n : 0;
}
#define GN 96u
#define NO_SLOT UINT32_MAX

typedef struct GraphResource {
    char name[GN];
    uint32_t kind, flags, initial, final, defined, runtime_defined, physical, first, last;
    int imported;
    SageGpuBuffer buffer;
    SageGpuTexture texture;
    SageGpuBufferDesc bd;
    SageGpuTextureDescEx td;
    SageGpuResourceInfo info;
} GraphResource;
typedef struct GraphPass {
    char name[GN];
    SageGraphPassKind kind;
    SageGraphQueue queue;
    SageGraphRecordFn record;
    void *user;
    SageGraphAttachment colors[SAGE_GPU_MAX_COLOR_ATTACHMENTS], depth;
    uint32_t color_count;
    int has_depth, raster_set, external_contract;
    SageGpuRenderPass native;
} GraphPass;
typedef struct GraphUse {
    uint32_t pass, resource, access, flags;
} GraphUse;
typedef struct GraphPhysical {
    uint32_t kind, state;
    int occupied;
    uint64_t serial, bytes;
    SageGpuBuffer buffer;
    SageGpuTexture texture;
    SageGpuBufferDesc bd;
    SageGpuTextureDescEx td;
} GraphPhysical;
typedef struct GraphBarrier {
    uint32_t pass, resource, before, after;
} GraphBarrier;
typedef struct RetiredPass {
    SageGpuRenderPass handle;
    uint64_t serial;
} RetiredPass;
struct SageRenderGraph {
    SageAllocator alloc;
    SageGpuDevice *gpu;
    SageGraphConfig cfg;
    SageGraphStats stats;
    GraphResource *resources;
    SageGraphImportBinding *binding_workspace;
    GraphPass *passes;
    GraphUse *uses;
    GraphPhysical *physical;
    GraphBarrier *barriers;
    RetiredPass *retired;
    uint32_t retired_count;
    uint8_t *explicit_edges, *edges, *readers;
    uint32_t *order, *indegree, *last_writer;
    uint64_t epoch;
    uint32_t nr, np, nu, current;
    int violation, external_ack;
    char error[256];
};
static uint64_t graph_now(SageRenderGraph *g) {
    return g->cfg.clock_ns ? g->cfg.clock_ns(g->cfg.clock_context) : sage_trace_now(g->cfg.trace);
}
static SageResult graph_fail(SageRenderGraph *g, SageResult code, const char *fmt, ...) {
    va_list args;
    if (g) {
        va_start(args, fmt);
        vsnprintf(g->error, sizeof(g->error), fmt, args);
        va_end(args);
    }
    return code;
}
static void graph_name(char out[GN], const char *name) {
    size_t i = 0;
    if (!name)
        name = "unnamed";
    /* ASCII debug names, escape other bytes deterministically at the boundary. */
    for (; i < GN - 1 && name[i]; ++i)
        out[i] = (name[i] >= 32 && name[i] < 127) ? name[i] : '?';
    out[i] = 0;
}
static uint64_t graph_id(SageRenderGraph *g, uint32_t i) { return (g->epoch << 13) | i; }
static uint32_t graph_index(SageRenderGraph *g, uint64_t id, uint32_t count, int pass) {
    uint32_t i = (uint32_t)(id & 4095);
    if ((id >> 13) != g->epoch || ((id >> 12) & 1) != (uint64_t)pass || i >= count)
        return NO_SLOT;
    return i;
}
static SageResult graph_idle(SageRenderGraph *g) {
    SageGpuCapabilities caps;
    if (!g)
        return SAGE_ERR_ARGUMENT;
    if (g->stats.executing)
        return graph_fail(g, SAGE_ERR_BUSY, "graph is recording");
    if (sage_gpu_capabilities(g->gpu, &caps, sizeof(caps)) != SAGE_OK ||
        (caps.device_lost || caps.device_error))
        return graph_fail(g, SAGE_ERR_RENDER, "device unavailable/lost; recreate owning device");
    if (caps.frame_active)
        return graph_fail(g, SAGE_ERR_BUSY, "owning device is already recording");
    return SAGE_OK;
}
static uint64_t graph_completed(SageRenderGraph *g) {
    SageGpuCapabilities caps;
    memset(&caps, 0, sizeof(caps));
    sage_gpu_capabilities(g->gpu, &caps, sizeof(caps));
    return caps.completed;
}
static void graph_collect(SageRenderGraph *g) {
    uint32_t i = 0;
    uint64_t completed = graph_completed(g);
    while (i < g->retired_count) {
        if (g->retired[i].serial <= completed) {
            sage_gpu_render_pass_destroy(g->gpu, g->retired[i].handle);
            g->retired[i] = g->retired[--g->retired_count];
        } else
            ++i;
    }
}
SageGraphConfig sage_graph_config_default(void) {
    SageGraphConfig c;
    memset(&c, 0, sizeof(c));
    c.abi_version = SAGE_RENDER_GRAPH_ABI_VERSION;
    c.max_passes = 64;
    c.max_resources = 128;
    c.max_uses = 1024;
    c.max_physical = 256;
    c.memory_budget_bytes = 128u << 20;
    c.forbid_recording_compiles = 1;
    return c;
}
SageRenderGraph *sage_graph_create(SageGpuDevice *gpu, const SageGraphConfig *config,
                                   const SageAllocator *a) {
    SageGraphConfig c = config ? *config : sage_graph_config_default();
    SageRenderGraph *g;
    SageGpuCapabilities status;
    if (!gpu || c.abi_version != SAGE_RENDER_GRAPH_ABI_VERSION || !c.max_passes ||
        c.max_passes > 512 || !c.max_resources || c.max_resources > 4096 || !c.max_uses ||
        c.max_uses > 65536 || !c.max_physical || c.max_physical > 8192 || !c.memory_budget_bytes)
        return NULL;
    if (sage_gpu_capabilities(gpu, &status, sizeof(status)) != SAGE_OK || status.frame_active ||
        (status.device_lost || status.device_error))
        return NULL;
    g = (SageRenderGraph *)sage_calloc(a, 1, sizeof(*g));
    if (!g)
        return NULL;
    g->alloc = a ? *a : sage_allocator_default();
    g->gpu = gpu;
    g->cfg = c;
    g->epoch = graph_nonce();
    g->current = NO_SLOT;
    if (!g->epoch) {
        sage_free(&g->alloc, g);
        return NULL;
    }
#define GALLOC(member, n, type) g->member = (type *)sage_calloc(&g->alloc, n, sizeof(type))
    GALLOC(barriers, (size_t)c.max_uses + c.max_resources, GraphBarrier);
    GALLOC(binding_workspace, c.max_resources, SageGraphImportBinding);
    GALLOC(resources, c.max_resources, GraphResource);
    GALLOC(passes, c.max_passes, GraphPass);
    GALLOC(uses, c.max_uses, GraphUse);
    GALLOC(physical, c.max_physical, GraphPhysical);
    GALLOC(retired, c.max_passes * 2, RetiredPass);
    GALLOC(explicit_edges, (size_t)c.max_passes * c.max_passes, uint8_t);
    GALLOC(edges, (size_t)c.max_passes * c.max_passes, uint8_t);
    GALLOC(readers, (size_t)c.max_resources * c.max_passes, uint8_t);
    GALLOC(order, c.max_passes, uint32_t);
    GALLOC(indegree, c.max_passes, uint32_t);
    GALLOC(last_writer, c.max_resources, uint32_t);
#undef GALLOC
    if (!g->binding_workspace || !g->barriers || !g->resources || !g->passes || !g->uses ||
        !g->physical || !g->retired || !g->explicit_edges || !g->edges || !g->readers ||
        !g->order || !g->indegree || !g->last_writer) {
        sage_graph_destroy(g);
        return NULL;
    }
    return g;
}
static void graph_drop_physical(SageRenderGraph *g, uint32_t i) {
    GraphPhysical *p = &g->physical[i];
    if (p->kind)
        sage_gpu_texture_destroy(g->gpu, p->texture);
    else
        sage_gpu_buffer_destroy(g->gpu, p->buffer);
    g->stats.physical_bytes -= p->bytes;
    --g->stats.physical;
    memset(p, 0, sizeof(*p));
}
SageResult sage_graph_destroy(SageRenderGraph *g) {
    uint32_t i;
    SageAllocator a;
    if (!g)
        return SAGE_OK;
    if (g->stats.executing)
        return SAGE_ERR_BUSY;
    {
        SageGpuCapabilities c;
        if (sage_gpu_capabilities(g->gpu, &c, sizeof(c)) == SAGE_OK && c.frame_active)
            return SAGE_ERR_BUSY;
    }
    (void)sage_gpu_device_wait_idle(g->gpu);
    if (g->passes)
        for (i = 0; i < g->np; ++i)
            if (g->passes[i].native)
                sage_gpu_render_pass_destroy(g->gpu, g->passes[i].native);
    if (g->retired)
        for (i = 0; i < g->retired_count; ++i)
            sage_gpu_render_pass_destroy(g->gpu, g->retired[i].handle);
    if (g->physical)
        for (i = 0; i < g->cfg.max_physical; ++i)
            if (g->physical[i].occupied)
                graph_drop_physical(g, i);
    a = g->alloc;
    sage_free(&a, g->barriers);
    sage_free(&a, g->binding_workspace);
    sage_free(&a, g->resources);
    sage_free(&a, g->passes);
    sage_free(&a, g->uses);
    sage_free(&a, g->physical);
    sage_free(&a, g->retired);
    sage_free(&a, g->explicit_edges);
    sage_free(&a, g->edges);
    sage_free(&a, g->readers);
    sage_free(&a, g->order);
    sage_free(&a, g->indegree);
    sage_free(&a, g->last_writer);
    sage_free(&a, g);
    return SAGE_OK;
}
SageResult sage_graph_reset(SageRenderGraph *g) {
    uint32_t i, n = 0;
    SageResult r = graph_idle(g);
    if (r != SAGE_OK)
        return r;
    uint64_t nonce = graph_nonce();
    if (!nonce)
        return graph_fail(g, SAGE_ERR_LIMIT, "graph identity space exhausted");
    graph_collect(g);
    for (i = 0; i < g->np; ++i)
        if (g->passes[i].native)
            ++n;
    if (n > g->cfg.max_passes * 2 - g->retired_count)
        return graph_fail(g, SAGE_ERR_BUSY, "retirement table full; poll submissions");
    for (i = 0; i < g->np; ++i)
        if (g->passes[i].native) {
            RetiredPass *p = &g->retired[g->retired_count++];
            p->handle = g->passes[i].native;
            p->serial = g->stats.last_submission;
        }
    g->epoch = nonce;
    g->np = g->nr = g->nu = 0;
    g->stats.compiled = 0;
    g->stats.passes = g->stats.resources = g->stats.dependencies = g->stats.barriers = 0;
    g->stats.reuses = g->stats.load_continuations = 0;
    g->stats.logical_bytes = g->stats.compile_ns = g->stats.submit_ns = 0;
    g->error[0] = 0;
    memset(g->explicit_edges, 0, (size_t)g->cfg.max_passes * g->cfg.max_passes);
    graph_collect(g);
    return SAGE_OK;
}
SageResult sage_graph_trim(SageRenderGraph *g) {
    uint32_t i;
    uint64_t completed;
    SageResult r = graph_idle(g);
    if (r != SAGE_OK)
        return r;
    if (g->nr || g->np)
        return graph_fail(g, SAGE_ERR_BUSY, "reset before trimming live graph resources");
    graph_collect(g);
    completed = graph_completed(g);
    for (i = 0; i < g->cfg.max_physical; ++i)
        if (g->physical[i].occupied && g->physical[i].serial > completed)
            return SAGE_ERR_BUSY;
    for (i = 0; i < g->cfg.max_physical; ++i)
        if (g->physical[i].occupied)
            graph_drop_physical(g, i);
    return SAGE_OK;
}
static GraphResource *graph_new_resource(SageRenderGraph *g, const char *name, uint32_t flags) {
    GraphResource *r;
    if (!g || g->stats.executing || g->stats.compiled || g->nr == g->cfg.max_resources ||
        flags & ~(SAGE_GRAPH_PERSISTENT | SAGE_GRAPH_EXPORT))
        return NULL;
    r = &g->resources[g->nr++];
    memset(r, 0, sizeof(*r));
    graph_name(r->name, name);
    r->flags = flags;
    r->physical = NO_SLOT;
    return r;
}
SageGraphResource sage_graph_buffer(SageRenderGraph *g, const char *name,
                                    const SageGpuBufferDesc *desc, uint32_t flags) {
    GraphResource *r;
    if (!desc || !desc->size_bytes || desc->initial_data)
        return 0;
    r = graph_new_resource(g, name, flags);
    if (!r)
        return 0;
    r->bd = *desc;
    r->info.size_bytes = desc->size_bytes;
    r->info.usage = desc->usage;
    return graph_id(g, g->nr - 1);
}
SageGraphResource sage_graph_texture(SageRenderGraph *g, const char *name,
                                     const SageGpuTextureDescEx *desc, uint32_t flags) {
    GraphResource *r;
    uint64_t bytes, d, l;
    if (!desc || !desc->base.width || !desc->base.height)
        return 0;
    bytes = sage_gpu_estimate_texture_bytes(desc->base.format, desc->base.width, desc->base.height,
                                            desc->base.mip_levels);
    d = desc->depth ? desc->depth : 1;
    l = desc->layers ? desc->layers : 1;
    if (!bytes || d > UINT64_MAX / bytes || l > UINT64_MAX / (bytes * d))
        return 0;
    r = graph_new_resource(g, name, flags);
    if (!r)
        return 0;
    r->td = *desc;
    r->kind = 1;
    r->info.texture = 1;
    r->info.size_bytes = bytes * d * l;
    r->info.usage = desc->base.usage;
    return graph_id(g, g->nr - 1);
}
static SageGraphResource graph_import(SageRenderGraph *g, const char *name, SageGpuBuffer b,
                                      SageGpuTexture t, uint32_t access, int32_t defined) {
    GraphResource *r;
    SageGpuResourceInfo info;
    uint32_t i;
    if (!g || access & ~SAGE_GPU_ACCESS_ALL || (!!b == !!t))
        return 0;
    if (sage_gpu_resource_info(g->gpu, b, t, &info) != SAGE_OK)
        return 0;
    for (i = 0; i < g->nr; ++i)
        if (g->resources[i].imported &&
            ((b && g->resources[i].buffer == b) || (t && g->resources[i].texture == t))) {
            graph_fail(g, SAGE_ERR_ARGUMENT, "duplicate import aliases an existing graph resource");
            return 0;
        }
    r = graph_new_resource(g, name, SAGE_GRAPH_PERSISTENT);
    if (!r)
        return 0;
    r->imported = 1;
    r->buffer = b;
    r->texture = t;
    r->kind = t != 0;
    r->initial = access;
    r->defined = defined != 0;
    r->info = info;
    r->bd.memory = info.memory;
    if (t) {
        r->td.base.width = info.width;
        r->td.base.height = info.height;
        r->td.base.format = info.format;
        r->td.base.usage = info.usage;
        r->td.depth = info.depth;
        r->td.layers = info.layers;
        r->td.type = info.type;
    }
    return graph_id(g, g->nr - 1);
}
SageGraphResource sage_graph_import_buffer(SageRenderGraph *g, const char *n, SageGpuBuffer b,
                                           uint32_t a, int32_t d) {
    return graph_import(g, n, b, 0, a, d);
}
SageGraphResource sage_graph_import_texture(SageRenderGraph *g, const char *n, SageGpuTexture t,
                                            uint32_t a, int32_t d) {
    return graph_import(g, n, 0, t, a, d);
}
SageResult sage_graph_bind_imports(SageRenderGraph *g, const SageGraphImportBinding *bindings,
                                   uint32_t count) {
    uint32_t i, j;
    SageResult result = graph_idle(g);
    if (result != SAGE_OK)
        return result;
    if ((count && !bindings) || count > g->nr)
        return SAGE_ERR_ARGUMENT;
    for (i = 0; i < g->nr; ++i) {
        SageGraphImportBinding *w = &g->binding_workspace[i];
        GraphResource *r = &g->resources[i];
        memset(w, 0, sizeof(*w));
        w->buffer = r->buffer;
        w->texture = r->texture;
    }
    for (i = 0; i < count; ++i) {
        const SageGraphImportBinding *b = &bindings[i];
        uint32_t index = graph_index(g, b->resource, g->nr, 0);
        SageGpuResourceInfo info;
        GraphResource *r;
        if (index == NO_SLOT || !g->resources[index].imported || (!!b->buffer == !!b->texture) ||
            b->initial_access & ~SAGE_GPU_ACCESS_ALL || (b->defined && !b->initial_access))
            return graph_fail(g, SAGE_ERR_ARGUMENT, "invalid import binding");
        r = &g->resources[index];
        if (r->kind != (b->texture != 0))
            return SAGE_ERR_ARGUMENT;
        if (g->binding_workspace[index].resource)
            return graph_fail(g, SAGE_ERR_ARGUMENT, "duplicate import binding");
        result = sage_gpu_resource_info(g->gpu, b->buffer, b->texture, &info);
        if (result != SAGE_OK)
            return result;
        if (info.size_bytes != r->info.size_bytes || info.usage != r->info.usage ||
            info.memory != r->info.memory || info.width != r->info.width ||
            info.height != r->info.height || info.depth != r->info.depth ||
            info.layers != r->info.layers || info.format != r->info.format ||
            info.type != r->info.type)
            return graph_fail(g, SAGE_ERR_ARGUMENT,
                              "import binding changes the compiled resource shape/usage");
        g->binding_workspace[index] = *b;
    }
    for (i = 0; i < g->nr; ++i)
        if (g->resources[i].imported)
            for (j = 0; j < i; ++j)
                if (g->resources[j].imported) {
                    const SageGraphImportBinding *a = &g->binding_workspace[i],
                                                 *b = &g->binding_workspace[j];
                    if ((a->buffer && a->buffer == b->buffer) ||
                        (a->texture && a->texture == b->texture))
                        return graph_fail(g, SAGE_ERR_ARGUMENT,
                                          "import bindings alias logical resources");
                }
    for (i = 0; i < g->nr; ++i)
        if (g->binding_workspace[i].resource) {
            const SageGraphImportBinding *b = &g->binding_workspace[i];
            GraphResource *r = &g->resources[i];
            r->buffer = b->buffer;
            r->texture = b->texture;
            r->initial = b->initial_access;
            r->defined = b->defined != 0;
        }
    return SAGE_OK;
}
SageGraphPass sage_graph_pass(SageRenderGraph *g, const char *name, SageGraphPassKind kind,
                              SageGraphQueue queue, SageGraphRecordFn record, void *data) {
    GraphPass *p;
    if (!g || g->stats.compiled || g->stats.executing || g->np == g->cfg.max_passes ||
        (uint32_t)kind > SAGE_GRAPH_EXTERNAL || (uint32_t)queue > SAGE_GRAPH_TRANSFER_QUEUE)
        return 0;
    p = &g->passes[g->np++];
    memset(p, 0, sizeof(*p));
    graph_name(p->name, name);
    p->kind = kind;
    p->queue = queue;
    p->record = record;
    p->user = data;
    return graph_id(g, g->np - 1) | (UINT64_C(1) << 12);
}
SageResult sage_graph_use(SageRenderGraph *g, SageGraphPass ph, SageGraphResource rh,
                          uint32_t access, uint32_t flags) {
    uint32_t p, r, i;
    if (!g || g->stats.compiled || g->stats.executing)
        return SAGE_ERR_BUSY;
    p = graph_index(g, ph, g->np, 1);
    r = graph_index(g, rh, g->nr, 0);
    if (p == NO_SLOT || r == NO_SLOT || !access || access & ~SAGE_GPU_ACCESS_ALL ||
        flags & ~SAGE_GRAPH_DISCARD_AFTER)
        return SAGE_ERR_ARGUMENT;
    if (g->nu == g->cfg.max_uses)
        return SAGE_ERR_LIMIT;
    for (i = 0; i < g->nu; ++i)
        if (g->uses[i].pass == p && g->uses[i].resource == r)
            return graph_fail(g, SAGE_ERR_ARGUMENT,
                              "duplicate resource use in %s; combine access masks",
                              g->passes[p].name);
    g->uses[g->nu].pass = p;
    g->uses[g->nu].resource = r;
    g->uses[g->nu].access = access;
    g->uses[g->nu].flags = flags;
    ++g->nu;
    return SAGE_OK;
}
SageResult sage_graph_after(SageRenderGraph *g, SageGraphPass after, SageGraphPass before) {
    uint32_t a, b;
    if (!g || g->stats.compiled || g->stats.executing)
        return SAGE_ERR_BUSY;
    a = graph_index(g, after, g->np, 1);
    b = graph_index(g, before, g->np, 1);
    if (a == NO_SLOT || b == NO_SLOT || a == b)
        return SAGE_ERR_ARGUMENT;
    g->explicit_edges[(size_t)b * g->cfg.max_passes + a] = 1;
    return SAGE_OK;
}
SageResult sage_graph_raster(SageRenderGraph *g, SageGraphPass ph,
                             const SageGraphAttachment *colors, uint32_t count,
                             const SageGraphAttachment *depth) {
    uint32_t p, i, start;
    GraphPass *pass;
    SageResult result = SAGE_OK;
    if (!g || g->stats.compiled || g->stats.executing || (count && !colors) ||
        count > SAGE_GPU_MAX_COLOR_ATTACHMENTS || (!count && !depth))
        return SAGE_ERR_ARGUMENT;
    p = graph_index(g, ph, g->np, 1);
    if (p == NO_SLOT)
        return SAGE_ERR_ARGUMENT;
    pass = &g->passes[p];
    if (pass->kind != SAGE_GRAPH_RASTER || pass->raster_set)
        return SAGE_ERR_ARGUMENT;
    start = g->nu;
    for (i = 0; i < count + (depth ? 1 : 0); ++i) {
        const SageGraphAttachment *a = i < count ? colors + i : depth;
        uint32_t ri = graph_index(g, a->resource, g->nr, 0), mask;
        if (ri == NO_SLOT || !g->resources[ri].kind ||
            (uint32_t)a->load > SAGE_GPU_LOAD_OP_DONT_CARE ||
            (uint32_t)a->store > SAGE_GPU_STORE_OP_DONT_CARE) {
            result = SAGE_ERR_ARGUMENT;
            break;
        }
        mask = i < count ? SAGE_GPU_ACCESS_COLOR_WRITE : SAGE_GPU_ACCESS_DEPTH_WRITE;
        if (a->load == SAGE_GPU_LOAD_OP_LOAD)
            mask |= i < count ? SAGE_GPU_ACCESS_COLOR_READ : SAGE_GPU_ACCESS_DEPTH_READ;
        result =
            sage_graph_use(g, ph, a->resource, mask,
                           a->store == SAGE_GPU_STORE_OP_DONT_CARE ? SAGE_GRAPH_DISCARD_AFTER : 0);
        if (result != SAGE_OK)
            break;
    }
    if (result != SAGE_OK) {
        g->nu = start;
        return result;
    }
    if (count)
        memcpy(pass->colors, colors, count * sizeof(*colors));
    if (depth)
        pass->depth = *depth;
    pass->color_count = count;
    pass->has_depth = depth != NULL;
    pass->raster_set = 1;
    return SAGE_OK;
}
SageResult sage_graph_export(SageRenderGraph *g, SageGraphResource h, uint32_t access) {
    uint32_t i;
    if (!g || g->stats.compiled || g->stats.executing)
        return SAGE_ERR_BUSY;
    i = graph_index(g, h, g->nr, 0);
    if (i == NO_SLOT || !access || access & ~SAGE_GPU_ACCESS_ALL)
        return SAGE_ERR_ARGUMENT;
    g->resources[i].flags |= SAGE_GRAPH_EXPORT;
    g->resources[i].final = access;
    return SAGE_OK;
}
SageResult sage_graph_external_contract(SageRenderGraph *g, SageGraphPass h, SageGraphQueue queue) {
    uint32_t i;
    if (!g || g->stats.compiled || g->stats.executing)
        return SAGE_ERR_BUSY;
    i = graph_index(g, h, g->np, 1);
    if (i == NO_SLOT || g->passes[i].kind != SAGE_GRAPH_EXTERNAL)
        return SAGE_ERR_ARGUMENT;
    if (queue != SAGE_GRAPH_GRAPHICS)
        return graph_fail(
            g, SAGE_ERR_UNSUPPORTED,
            "external queue ownership transfer requires a native multi-queue backend");
    g->passes[i].external_contract = 1;
    return SAGE_OK;
}
SageResult sage_graph_external_acknowledge(SageRenderGraph *g) {
    if (!g || !g->stats.executing || g->current == NO_SLOT ||
        g->passes[g->current].kind != SAGE_GRAPH_EXTERNAL)
        return SAGE_ERR_ARGUMENT;
    g->external_ack = 1;
    return SAGE_OK;
}
static SageResult graph_access(SageRenderGraph *g, GraphResource *r, uint32_t access) {
    uint32_t u = r->info.usage, allowed = 0;
    if (r->kind) {
        unsigned domains = 0;
        domains += (access & SAGE_GPU_ACCESS_SAMPLED) != 0;
        domains += (access & (SAGE_GPU_ACCESS_COLOR_READ | SAGE_GPU_ACCESS_COLOR_WRITE)) != 0;
        domains += (access & (SAGE_GPU_ACCESS_DEPTH_READ | SAGE_GPU_ACCESS_DEPTH_WRITE)) != 0;
        domains += (access & (SAGE_GPU_ACCESS_TRANSFER_READ | SAGE_GPU_ACCESS_TRANSFER_WRITE)) != 0;
        if (domains > 1)
            return graph_fail(g, SAGE_ERR_ARGUMENT, "%s: incompatible simultaneous image layouts",
                              r->name);
        if (u & SAGE_GPU_TEXTURE_SAMPLED)
            allowed |= SAGE_GPU_ACCESS_SAMPLED;
        if (u & SAGE_GPU_TEXTURE_COLOR_ATTACHMENT)
            allowed |= SAGE_GPU_ACCESS_COLOR_READ | SAGE_GPU_ACCESS_COLOR_WRITE;
        if (u & SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT)
            allowed |= SAGE_GPU_ACCESS_DEPTH_READ | SAGE_GPU_ACCESS_DEPTH_WRITE;
        if (u & SAGE_GPU_TEXTURE_TRANSFER_SRC)
            allowed |= SAGE_GPU_ACCESS_TRANSFER_READ;
        if (u & SAGE_GPU_TEXTURE_TRANSFER_DST)
            allowed |= SAGE_GPU_ACCESS_TRANSFER_WRITE;
        if ((u & SAGE_GPU_TEXTURE_TRANSIENT) &&
            access & (SAGE_GPU_ACCESS_SAMPLED | SAGE_GPU_ACCESS_TRANSFER_READ |
                      SAGE_GPU_ACCESS_TRANSFER_WRITE))
            return graph_fail(g, SAGE_ERR_ARGUMENT,
                              "%s: tile-local attachment cannot escape to sampling/copy", r->name);
    } else {
        if (u & SAGE_GPU_BUFFER_STORAGE)
            allowed |= SAGE_GPU_ACCESS_STORAGE_READ | SAGE_GPU_ACCESS_STORAGE_WRITE;
        if (u & SAGE_GPU_BUFFER_VERTEX)
            allowed |= SAGE_GPU_ACCESS_VERTEX;
        if (u & SAGE_GPU_BUFFER_INDEX)
            allowed |= SAGE_GPU_ACCESS_INDEX;
        if (u & SAGE_GPU_BUFFER_UNIFORM)
            allowed |= SAGE_GPU_ACCESS_UNIFORM;
        if (u & SAGE_GPU_BUFFER_INDIRECT)
            allowed |= SAGE_GPU_ACCESS_INDIRECT;
        if (u & SAGE_GPU_BUFFER_TRANSFER_SRC)
            allowed |= SAGE_GPU_ACCESS_TRANSFER_READ;
        if (u & SAGE_GPU_BUFFER_TRANSFER_DST)
            allowed |= SAGE_GPU_ACCESS_TRANSFER_WRITE;
        if (r->bd.memory == SAGE_GPU_MEMORY_HOST_VISIBLE)
            allowed |= SAGE_GPU_ACCESS_HOST_READ | SAGE_GPU_ACCESS_HOST_WRITE;
    }
    if (access & ~allowed)
        return graph_fail(g, SAGE_ERR_ARGUMENT,
                          "%s: access 0x%x incompatible with resource usage 0x%x", r->name, access,
                          u);
    return SAGE_OK;
}
static void graph_edge(SageRenderGraph *g, uint32_t from, uint32_t to) {
    if (from != NO_SLOT && from != to)
        g->edges[(size_t)from * g->cfg.max_passes + to] = 1;
}
static int graph_compatible(const GraphPhysical *p, const GraphResource *r) {
    if (p->kind != r->kind)
        return 0;
    if (r->kind)
        return p->td.base.width == r->td.base.width && p->td.base.height == r->td.base.height &&
               p->td.base.mip_levels == r->td.base.mip_levels &&
               p->td.base.format == r->td.base.format && p->td.base.usage == r->td.base.usage &&
               p->td.type == r->td.type && p->td.depth == r->td.depth &&
               p->td.layers == r->td.layers;
    return p->bd.size_bytes == r->bd.size_bytes && p->bd.usage == r->bd.usage &&
           p->bd.memory == r->bd.memory;
}
static SageResult graph_allocate(SageRenderGraph *g) {
    uint32_t i, j, k;
    uint64_t completed = graph_completed(g);
    SageResult result;
    for (i = 0; i < g->nr; ++i) {
        GraphResource *r = &g->resources[i];
        uint32_t chosen = NO_SLOT, empty = NO_SLOT;
        if (r->imported || r->first == NO_SLOT)
            continue;
        for (j = 0; j < g->cfg.max_physical; ++j) {
            GraphPhysical *p = &g->physical[j];
            int conflict = 0;
            if (!p->occupied) {
                if (empty == NO_SLOT)
                    empty = j;
                continue;
            }
            if (p->serial > completed || !graph_compatible(p, r))
                continue;
            for (k = 0; k < i; ++k) {
                GraphResource *other = &g->resources[k];
                if (other->imported || other->physical != j)
                    continue;
                if ((r->flags | other->flags) & SAGE_GRAPH_PERSISTENT ||
                    !(r->last < other->first || other->last < r->first)) {
                    conflict = 1;
                    break;
                }
            }
            if (!conflict) {
                chosen = j;
                ++g->stats.reuses;
                break;
            }
        }
        if (chosen == NO_SLOT) {
            GraphPhysical *p;
            if (r->info.size_bytes > g->cfg.memory_budget_bytes)
                return graph_fail(g, SAGE_ERR_LIMIT, "graph object exceeds memory budget");
            /* Reclaim completed, unused cache entries before reporting capacity
             * pressure. Old resize shapes cannot exhaust an idle pool. */
            if (empty == NO_SLOT ||
                g->stats.physical_bytes > g->cfg.memory_budget_bytes - r->info.size_bytes) {
                for (j = 0; j < g->cfg.max_physical; ++j) {
                    GraphPhysical *old = &g->physical[j];
                    int assigned = 0;
                    if (!old->occupied || old->serial > completed)
                        continue;
                    for (k = 0; k < i; ++k)
                        if (!g->resources[k].imported && g->resources[k].physical == j) {
                            assigned = 1;
                            break;
                        }
                    if (assigned)
                        continue;
                    graph_drop_physical(g, j);
                    if (empty == NO_SLOT)
                        empty = j;
                    if (g->stats.physical_bytes <= g->cfg.memory_budget_bytes - r->info.size_bytes)
                        break;
                }
            }
            if (empty == NO_SLOT)
                return graph_fail(g, SAGE_ERR_LIMIT,
                                  "physical table full of live/pending resources");
            if (g->stats.physical_bytes > g->cfg.memory_budget_bytes - r->info.size_bytes)
                return graph_fail(g, SAGE_ERR_LIMIT, "graph physical-object budget exceeded");
            chosen = empty;
            p = &g->physical[chosen];
            memset(p, 0, sizeof(*p));
            p->kind = r->kind;
            p->bd = r->bd;
            p->td = r->td;
            if (r->kind)
                result = sage_gpu_texture_create_ex(g->gpu, &r->td, &p->texture);
            else if (r->bd.memory == SAGE_GPU_MEMORY_DEVICE_LOCAL)
                result = sage_gpu_buffer_create_local(g->gpu, &r->bd, &p->buffer);
            else
                result = sage_gpu_buffer_create(g->gpu, &r->bd, &p->buffer);
            if (result != SAGE_OK)
                return graph_fail(g, result, "allocation failed for %s", r->name);
            p->occupied = 1;
            p->bytes = r->info.size_bytes;
            ++g->stats.physical;
            g->stats.physical_bytes += p->bytes;
            if (g->stats.physical_bytes > g->stats.peak_physical_bytes)
                g->stats.peak_physical_bytes = g->stats.physical_bytes;
        }
        r->physical = chosen;
        r->buffer = g->physical[chosen].buffer;
        r->texture = g->physical[chosen].texture;
    }
    return SAGE_OK;
}
SageResult sage_graph_compile(SageRenderGraph *g) {
    uint32_t i, j, k, position;
    uint64_t begin;
    SageResult result;
    SageGpuInfo info;
    result = graph_idle(g);
    if (result != SAGE_OK)
        return result;
    if (g->stats.compiled)
        return SAGE_OK;
    begin = graph_now(g);
    g->error[0] = 0;
    g->stats.dependencies = g->stats.reuses = g->stats.load_continuations = 0;
    g->stats.logical_bytes = 0;
    graph_collect(g);
    memcpy(g->edges, g->explicit_edges, (size_t)g->cfg.max_passes * g->cfg.max_passes);
    memset(g->readers, 0, (size_t)g->cfg.max_resources * g->cfg.max_passes);
    memset(g->indegree, 0, g->cfg.max_passes * sizeof(uint32_t));
    sage_gpu_device_info(g->gpu, &info);
    for (i = 0; i < g->nr; ++i) {
        GraphResource *r = &g->resources[i];
        g->last_writer[i] = NO_SLOT;
        r->last = r->defined;
        r->physical = NO_SLOT;
        if (r->defined && !r->initial)
            return graph_fail(g, SAGE_ERR_ARGUMENT,
                              "%s: defined import needs an explicit initial access state", r->name);
        if (r->imported) {
            SageGpuResourceInfo current;
            if (sage_gpu_resource_info(g->gpu, r->buffer, r->texture, &current) != SAGE_OK)
                return graph_fail(g, SAGE_ERR_ARGUMENT, "stale imported handle: %s", r->name);
        }
        if (r->final && graph_access(g, r, r->final) != SAGE_OK)
            return SAGE_ERR_ARGUMENT;
    }
    for (i = 0; i < g->np; ++i) {
        GraphPass *p = &g->passes[i];
        if (p->kind == SAGE_GRAPH_COMPUTE && !info.has_compute)
            return graph_fail(g, SAGE_ERR_UNSUPPORTED, "compute unavailable for %s", p->name);
        if (p->kind == SAGE_GRAPH_RASTER && !p->raster_set)
            return graph_fail(g, SAGE_ERR_ARGUMENT, "raster attachments missing: %s", p->name);
        if (p->kind == SAGE_GRAPH_EXTERNAL && (!p->external_contract || !p->record))
            return graph_fail(g, SAGE_ERR_ARGUMENT,
                              "external synchronization contract/callback missing: %s", p->name);
        for (j = 0; j < g->nu; ++j)
            if (g->uses[j].pass == i) {
                GraphUse *u = &g->uses[j];
                GraphResource *r = &g->resources[u->resource];
                result = graph_access(g, r, u->access);
                if (result != SAGE_OK)
                    return result;
                if (u->access & ~SAGE_GPU_ACCESS_WRITES) {
                    if (!r->last)
                        return graph_fail(g, SAGE_ERR_ARGUMENT, "%s reads undefined/discarded %s",
                                          p->name, r->name);
                    graph_edge(g, g->last_writer[u->resource], i);
                }
                if (u->access & SAGE_GPU_ACCESS_WRITES) {
                    graph_edge(g, g->last_writer[u->resource], i);
                    for (k = 0; k < g->np; ++k)
                        if (g->readers[(size_t)u->resource * g->cfg.max_passes + k])
                            graph_edge(g, k, i);
                    memset(g->readers + (size_t)u->resource * g->cfg.max_passes, 0,
                           g->cfg.max_passes);
                    g->last_writer[u->resource] = i;
                    r->last = (u->flags & SAGE_GRAPH_DISCARD_AFTER) == 0;
                } else
                    g->readers[(size_t)u->resource * g->cfg.max_passes + i] = 1;
            }
    }
    for (i = 0; i < g->nr; ++i) {
        GraphResource *r = &g->resources[i];
        if ((r->flags & SAGE_GRAPH_EXPORT) && !r->last)
            return graph_fail(g, SAGE_ERR_ARGUMENT, "export of undefined/discarded %s", r->name);
        r->first = NO_SLOT;
        r->last = 0;
    }
    for (i = 0; i < g->np; ++i)
        for (j = 0; j < g->np; ++j)
            if (g->edges[(size_t)i * g->cfg.max_passes + j]) {
                ++g->indegree[j];
                ++g->stats.dependencies;
            }
    for (position = 0; position < g->np; ++position) {
        for (i = 0; i < g->np && g->indegree[i] != 0; ++i) {
        }
        if (i == g->np)
            return graph_fail(g, SAGE_ERR_ARGUMENT,
                              "dependency cycle (including derived resource hazards)");
        g->order[position] = i;
        g->indegree[i] = NO_SLOT;
        for (j = 0; j < g->np; ++j)
            if (g->edges[(size_t)i * g->cfg.max_passes + j])
                --g->indegree[j];
        for (j = 0; j < g->nu; ++j)
            if (g->uses[j].pass == i) {
                GraphResource *r = &g->resources[g->uses[j].resource];
                if (r->first == NO_SLOT)
                    r->first = position;
                r->last = position;
            }
    }
    for (i = 0; i < g->nr; ++i) {
        GraphResource *r = &g->resources[i];
        if (r->first == NO_SLOT)
            continue;
        if (r->flags & SAGE_GRAPH_PERSISTENT) {
            r->first = 0;
            r->last = g->np;
        }
        if (r->flags & SAGE_GRAPH_EXPORT)
            r->last = g->np;
        if (UINT64_MAX - g->stats.logical_bytes < r->info.size_bytes)
            return SAGE_ERR_LIMIT;
        g->stats.logical_bytes += r->info.size_bytes;
    }
    result = graph_allocate(g);
    if (result != SAGE_OK)
        return result;
    for (i = 0; i < g->np; ++i)
        if (g->passes[i].kind == SAGE_GRAPH_RASTER) {
            GraphPass *p = &g->passes[i];
            SageGpuRenderPassDesc desc;
            uint32_t width = 0, height = 0;
            memset(&desc, 0, sizeof(desc));
            desc.color_attachment_count = p->color_count;
            desc.has_depth_attachment = p->has_depth;
            for (j = 0; j < p->color_count + (p->has_depth ? 1u : 0u); ++j) {
                SageGraphAttachment *a = j < p->color_count ? p->colors + j : &p->depth;
                GraphResource *r = &g->resources[graph_index(g, a->resource, g->nr, 0)];
                SageGpuAttachmentDesc *d =
                    j < p->color_count ? &desc.color_attachments[j] : &desc.depth_attachment;
                if (r->td.type != SAGE_GPU_TEXTURE_2D)
                    return graph_fail(g, SAGE_ERR_UNSUPPORTED,
                                      "layered/volume raster views are not supported");
                if (!width) {
                    width = r->td.base.width;
                    height = r->td.base.height;
                }
                if (width != r->td.base.width || height != r->td.base.height)
                    return graph_fail(g, SAGE_ERR_ARGUMENT, "attachment dimensions differ in %s",
                                      p->name);
                d->format = r->td.base.format;
                d->load_op = a->load;
                d->store_op = a->store;
                d->is_transient = (r->info.usage & SAGE_GPU_TEXTURE_TRANSIENT) != 0;
                if (d->is_transient &&
                    (a->load == SAGE_GPU_LOAD_OP_LOAD || a->store == SAGE_GPU_STORE_OP_STORE))
                    return graph_fail(
                        g, SAGE_ERR_ARGUMENT,
                        "tile-local attachment continuation/store must use a retained texture");
                if (a->load == SAGE_GPU_LOAD_OP_LOAD)
                    ++g->stats.load_continuations;
            }
            if (p->native) {
                sage_gpu_render_pass_destroy(g->gpu, p->native);
                p->native = 0;
            }
            result = sage_gpu_render_pass_create(g->gpu, &desc, &p->native);
            if (result != SAGE_OK)
                return graph_fail(g, result, "native render-pass creation failed: %s", p->name);
        }
    g->stats.passes = g->np;
    g->stats.resources = g->nr;
    g->stats.compiled = 1;
    g->stats.compile_ns = graph_now(g) - begin;
    return SAGE_OK;
}
static uint32_t graph_state(SageRenderGraph *g, GraphResource *r) {
    return r->imported ? r->initial : g->physical[r->physical].state;
}
static void graph_set_state(SageRenderGraph *g, GraphResource *r, uint32_t state) {
    if (r->imported)
        r->initial = state;
    else
        g->physical[r->physical].state = state;
}
static SageResult graph_barrier(SageRenderGraph *g, GraphResource *r, uint32_t state) {
    SageGpuResourceBarrier b;
    SageResult result;
    uint32_t before = graph_state(g, r);
    /* Repeated reads in the same state need no memory dependency. */
    if (before == state && !(before & SAGE_GPU_ACCESS_WRITES))
        return SAGE_OK;
    memset(&b, 0, sizeof(b));
    b.buffer = r->buffer;
    b.texture = r->texture;
    b.before = before;
    b.after = state;
    result = sage_gpu_cmd_resource_barrier(g->gpu, &b);
    if (result != SAGE_OK)
        return graph_fail(g, result, "barrier failed for %s", r->name);
    graph_set_state(g, r, state);
    {
        GraphBarrier *entry = &g->barriers[g->stats.barriers];
        entry->pass = g->current;
        entry->resource = (uint32_t)(r - g->resources);
        entry->before = before;
        entry->after = state;
    }
    ++g->stats.barriers;
    return SAGE_OK;
}
SageResult sage_graph_execute(SageRenderGraph *g) {
    uint32_t i, j;
    uint64_t begin, serial;
    int32_t old_policy = 0;
    SageResult result, end_result;
    SageGpuCapabilities caps;
    SageTraceScope root;
    result = graph_idle(g);
    if (result != SAGE_OK)
        return result;
    if (!g->stats.compiled)
        return graph_fail(g, SAGE_ERR_ARGUMENT, "compile graph before execution");
    g->error[0] = 0;
    /* Validate borrowed handles again before recording any commands. */
    for (i = 0; i < g->nr; ++i)
        if (g->resources[i].imported) {
            SageGpuResourceInfo info;
            GraphResource *r = &g->resources[i];
            if (sage_gpu_resource_info(g->gpu, r->buffer, r->texture, &info) != SAGE_OK)
                return graph_fail(g, SAGE_ERR_ARGUMENT, "retired imported resource %s", r->name);
        }
    /* Recheck definition state on every frame, including a prior frame's discard
     * and caller-provided history bindings. Reject before issuing commands. */
    for (i = 0; i < g->nr; ++i)
        g->resources[i].runtime_defined =
            (g->resources[i].imported || (g->resources[i].flags & SAGE_GRAPH_PERSISTENT))
                ? g->resources[i].defined
                : 0;
    for (i = 0; i < g->np; ++i)
        for (j = 0; j < g->nu; ++j)
            if (g->uses[j].pass == g->order[i]) {
                GraphUse *u = &g->uses[j];
                GraphResource *r = &g->resources[u->resource];
                if ((u->access & ~SAGE_GPU_ACCESS_WRITES) && !r->runtime_defined)
                    return graph_fail(g, SAGE_ERR_ARGUMENT,
                                      "frame reads undefined/discarded history: %s", r->name);
                if (u->access & SAGE_GPU_ACCESS_WRITES)
                    r->runtime_defined = (u->flags & SAGE_GRAPH_DISCARD_AFTER) == 0;
            }
    result =
        sage_gpu_pipeline_recording_policy(g->gpu, g->cfg.forbid_recording_compiles, &old_policy);
    if (result != SAGE_OK)
        return result;
    begin = graph_now(g);
    root = sage_trace_begin(g->cfg.trace, SAGE_TRACE_CPU, "render_graph.submit", 0);
    result = sage_gpu_frame_begin(g->gpu);
    if (result != SAGE_OK) {
        sage_gpu_pipeline_recording_policy(g->gpu, old_policy, NULL);
        sage_trace_end(&root, result);
        return graph_fail(g, result, "frame begin failed");
    }
    serial = sage_gpu_submission_next(g->gpu);
    g->stats.executing = 1;
    g->stats.barriers = 0;
    g->violation = 0;
    for (i = 0; i < g->np && result == SAGE_OK; ++i) {
        GraphPass *p = &g->passes[g->order[i]];
        SageTraceScope scope;
        g->current = g->order[i];
        g->external_ack = 0;
        scope = sage_trace_begin(g->cfg.trace,
                                 p->kind == SAGE_GRAPH_UPLOAD ? SAGE_TRACE_IO : SAGE_TRACE_CPU,
                                 p->name, 0);
        for (j = 0; j < g->nu && result == SAGE_OK; ++j)
            if (g->uses[j].pass == g->current)
                result = graph_barrier(g, &g->resources[g->uses[j].resource], g->uses[j].access);
        if (result == SAGE_OK && p->kind == SAGE_GRAPH_RASTER) {
            SageGpuRenderPassBegin info;
            memset(&info, 0, sizeof(info));
            info.render_pass = p->native;
            info.color_texture_count = p->color_count;
            for (j = 0; j < p->color_count; ++j) {
                GraphResource *r = &g->resources[graph_index(g, p->colors[j].resource, g->nr, 0)];
                info.color_textures[j] = r->texture;
                info.color_clears[j] = p->colors[j].clear;
                info.width = (int32_t)r->td.base.width;
                info.height = (int32_t)r->td.base.height;
            }
            if (p->has_depth) {
                GraphResource *r = &g->resources[graph_index(g, p->depth.resource, g->nr, 0)];
                info.depth_texture = r->texture;
                info.depth_clear = p->depth.clear;
                info.width = (int32_t)r->td.base.width;
                info.height = (int32_t)r->td.base.height;
            }
            result = sage_gpu_cmd_begin_render_pass(g->gpu, &info);
            if (result == SAGE_OK) {
                if (p->record)
                    result = p->record(g, g->gpu, p->user);
                end_result = sage_gpu_cmd_end_render_pass(g->gpu);
                if (result == SAGE_OK)
                    result = end_result;
            }
        } else if (result == SAGE_OK && p->record)
            result = p->record(g, g->gpu, p->user);
        if (result == SAGE_OK && p->kind == SAGE_GRAPH_EXTERNAL && !g->external_ack)
            result = graph_fail(
                g, SAGE_ERR_ARGUMENT,
                "external pass did not acknowledge its synchronization contract: %s", p->name);
        if (g->violation)
            result = graph_fail(g, SAGE_ERR_ARGUMENT,
                                "callback accessed an undeclared graph resource: %s", p->name);
        if (result != SAGE_OK && !g->error[0])
            graph_fail(g, result, "pass failed: %s", p->name);
        sage_trace_end(&scope, result);
    }
    g->current = NO_SLOT;
    if (result == SAGE_OK)
        for (i = 0; i < g->nr && result == SAGE_OK; ++i)
            if (g->resources[i].final)
                result = graph_barrier(g, &g->resources[i], g->resources[i].final);
    /* Submit already-recorded work even when a callback fails; retirement tokens
     * still refer to a real fence. The failed graph must be reset before reuse. */
    end_result = sage_gpu_frame_end(g->gpu);
    if (result == SAGE_OK && end_result != SAGE_OK)
        result = graph_fail(
            g, end_result,
            "frame submission failed; inspect device status and recreate after native loss");
    for (i = 0; i < g->nr; ++i) {
        GraphResource *r = &g->resources[i];
        if (!r->imported && r->physical != NO_SLOT)
            g->physical[r->physical].serial = serial;
    }
    g->stats.last_submission = serial;
    g->stats.submit_ns = graph_now(g) - begin;
    g->stats.executing = 0;
    if (result != SAGE_OK)
        g->stats.compiled = 0;
    else
        for (i = 0; i < g->nr; ++i)
            g->resources[i].defined = g->resources[i].runtime_defined;
    sage_gpu_pipeline_recording_policy(g->gpu, old_policy, NULL);
    sage_trace_end(&root, result);
    memset(&caps, 0, sizeof(caps));
    sage_gpu_capabilities(g->gpu, &caps, sizeof(caps));
    g->stats.driver_committed_bytes = caps.committed_bytes;
    g->stats.driver_peak_bytes = caps.peak_committed_bytes;
    g->stats.driver_allocations = caps.allocation_count;
    return result;
}
static GraphResource *graph_lookup(SageRenderGraph *g, SageGraphResource id) {
    uint32_t i, j;
    if (!g)
        return NULL;
    i = graph_index(g, id, g->nr, 0);
    if (i == NO_SLOT || !g->stats.compiled) {
        if (g->stats.executing)
            g->violation = 1;
        return NULL;
    }
    if (g->stats.executing) {
        for (j = 0; j < g->nu; ++j)
            if (g->uses[j].pass == g->current && g->uses[j].resource == i)
                return &g->resources[i];
        g->violation = 1;
        return NULL;
    }
    if (!(g->resources[i].flags & SAGE_GRAPH_EXPORT))
        return NULL;
    return &g->resources[i];
}
SageGpuBuffer sage_graph_get_buffer(SageRenderGraph *g, SageGraphResource h) {
    GraphResource *r = graph_lookup(g, h);
    return r && !r->kind ? r->buffer : 0;
}
SageGpuTexture sage_graph_get_texture(SageRenderGraph *g, SageGraphResource h) {
    GraphResource *r = graph_lookup(g, h);
    return r && r->kind ? r->texture : 0;
}
SageGpuRenderPass sage_graph_get_render_pass(SageRenderGraph *g, SageGraphPass h) {
    uint32_t i;
    if (!g || !g->stats.compiled)
        return 0;
    i = graph_index(g, h, g->np, 1);
    return i != NO_SLOT ? g->passes[i].native : 0;
}
void sage_graph_stats(const SageRenderGraph *g, SageGraphStats *out) {
    if (g && out)
        *out = g->stats;
}
const char *sage_graph_error(const SageRenderGraph *g) { return g ? g->error : "null graph"; }
typedef struct GraphWriter {
    char *out;
    size_t cap, n;
} GraphWriter;
static void graph_text(GraphWriter *w, const char *s) {
    while (*s) {
        if (w->out && w->cap && w->n < w->cap - 1)
            w->out[w->n] = *s;
        ++w->n;
        ++s;
    }
}
static void graph_string(GraphWriter *w, const char *s) {
    graph_text(w, "\"");
    while (*s) {
        char b[3] = {0, 0, 0};
        if (*s == '"' || *s == '\\') {
            b[0] = '\\';
            b[1] = *s;
        } else
            b[0] = *s;
        graph_text(w, b);
        ++s;
    }
    graph_text(w, "\"");
}
static void graph_format(GraphWriter *w, const char *fmt, ...) {
    char b[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(b, sizeof(b), fmt, args);
    va_end(args);
    graph_text(w, b);
}
size_t sage_graph_write_json(const SageRenderGraph *g, char *out, size_t cap) {
    GraphWriter w = {out, cap, 0};
    uint32_t i, j, n = 0;
    if (!g) {
        if (out && cap)
            out[0] = 0;
        return 0;
    }
    graph_format(&w,
                 "{\"schema_version\":1,\"compiled\":%s,\"actual_queue\":\"graphics\",\"passes\":[",
                 g->stats.compiled ? "true" : "false");
    for (i = 0; i < g->np; ++i) {
        const GraphPass *p = &g->passes[i];
        unsigned loads = p->has_depth && p->depth.load == SAGE_GPU_LOAD_OP_LOAD;
        for (j = 0; j < p->color_count; ++j)
            loads += p->colors[j].load == SAGE_GPU_LOAD_OP_LOAD;
        if (i)
            graph_text(&w, ",");
        graph_text(&w, "{\"name\":");
        graph_string(&w, p->name);
        graph_format(
            &w, ",\"id\":%u,\"kind\":%u,\"requested_queue\":%u,\"tile_load_continuation\":%s}", i,
            (unsigned)p->kind, (unsigned)p->queue,
            g->cfg.tiled_profile && p->kind == SAGE_GRAPH_RASTER && loads ? "true" : "false");
    }
    graph_text(&w, "],\"resources\":[");
    for (i = 0; i < g->nr; ++i) {
        const GraphResource *r = &g->resources[i];
        if (i)
            graph_text(&w, ",");
        graph_text(&w, "{\"name\":");
        graph_string(&w, r->name);
        graph_format(&w,
                     ",\"id\":%u,\"first\":%u,\"last\":%u,\"physical\":%u,\"bytes\":%llu,"
                     "\"imported\":%s}",
                     i, r->first, r->last, r->physical, (unsigned long long)r->info.size_bytes,
                     r->imported ? "true" : "false");
    }
    graph_text(&w, "],\"dependencies\":[");
    for (i = 0; i < g->np; ++i)
        for (j = 0; j < g->np; ++j)
            if (g->edges[(size_t)i * g->cfg.max_passes + j]) {
                if (n++)
                    graph_text(&w, ",");
                graph_format(&w, "[%u,%u]", i, j);
            }
    graph_text(&w, "],\"uses\":[");
    for (i = 0; i < g->nu; ++i) {
        const GraphUse *u = &g->uses[i];
        if (i)
            graph_text(&w, ",");
        graph_format(&w, "{\"pass\":%u,\"resource\":%u,\"access\":%u,\"discard_after\":%s}",
                     u->pass, u->resource, u->access,
                     u->flags & SAGE_GRAPH_DISCARD_AFTER ? "true" : "false");
    }
    graph_text(&w, "],\"logical_barriers_last_frame\":[");
    for (i = 0; i < g->stats.barriers; ++i) {
        const GraphBarrier *b = &g->barriers[i];
        if (i)
            graph_text(&w, ",");
        graph_format(&w, "{\"pass\":%u,\"resource\":%u,\"before\":%u,\"after\":%u}", b->pass,
                     b->resource, b->before, b->after);
    }
    graph_text(&w, "],\"execution_order\":[");
    for (i = 0; i < g->np && g->stats.compiled; ++i) {
        if (i)
            graph_text(&w, ",");
        graph_format(&w, "%u", g->order[i]);
    }
    graph_format(&w,
                 "],\"physical_bytes\":%llu,\"peak_physical_bytes\":%llu,\"reuses\":%u,\"barriers_"
                 "last_frame\":%u,\"compile_ns\":%llu,\"submit_ns\":%llu,\"driver_committed_"
                 "bytes\":%llu,\"driver_peak_bytes\":%llu,\"driver_allocations\":%llu}",
                 (unsigned long long)g->stats.physical_bytes,
                 (unsigned long long)g->stats.peak_physical_bytes, g->stats.reuses,
                 g->stats.barriers, (unsigned long long)g->stats.compile_ns,
                 (unsigned long long)g->stats.submit_ns,
                 (unsigned long long)g->stats.driver_committed_bytes,
                 (unsigned long long)g->stats.driver_peak_bytes,
                 (unsigned long long)g->stats.driver_allocations);
    if (out && cap)
        out[w.n < cap ? w.n : cap - 1] = 0;
    return w.n;
}
