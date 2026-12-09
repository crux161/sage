/* SPDX-License-Identifier: Apache-2.0 */
/* M20 portable sparse Eulerian gas: buoyancy, wind, colliders, sampling,
 * dense export, determinism and budget accounting. */
#include "sage/sage_fluid.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

typedef struct Heap {
    size_t calls, live, fail_at;
} Heap;
typedef union Header {
    size_t size;
    long double align;
} Header;
static void *heap_alloc(size_t n, void *raw) {
    Heap *h = raw;
    if (++h->calls == h->fail_at)
        return NULL;
    Header *p = malloc(sizeof(*p) + n);
    if (!p)
        return NULL;
    p->size = n;
    h->live += n;
    return p + 1;
}
static void heap_release(void *p, void *raw) {
    if (p) {
        Heap *h = raw;
        Header *a = (Header *)p - 1;
        h->live -= a->size;
        free(a);
    }
}
static void *heap_resize(void *p, size_t n, void *raw) {
    (void)p;
    (void)n;
    (void)raw;
    return NULL;
}

static SageFluidConfig gas_config(void) {
    SageFluidConfig c = sage_fluid_config_default();
    c.backend = SAGE_FLUID_CPU_GAS;
    c.capacity = 8;
    c.dimensions = 3;
    c.spacing_m = .08f;
    c.fixed_dt = 1.0f / 60.0f;
    c.max_substeps = 4;
    c.iterations = 10;
    c.memory_budget_bytes = 8u * 1024u * 1024u;
    for (int k = 0; k < 3; ++k) {
        c.bounds_min[k] = -2;
        c.bounds_max[k] = 2;
    }
    c.gas_emitter_radius_m = .3f;
    c.gas_emission_density = 10.0f;
    return c;
}

static SageFluidParticle source(float y, float temp) {
    SageFluidParticle p;
    memset(&p, 0, sizeof(p));
    p.position[0] = 0;
    p.position[1] = y;
    p.position[2] = 0;
    p.temperature_k = temp;
    return p;
}

static double centroid_y(const float *cells, uint32_t dims[3], float origin[3], float voxel[3]) {
    double sum = 0, weight = 0;
    for (uint32_t z = 0; z < dims[2]; ++z)
        for (uint32_t y = 0; y < dims[1]; ++y)
            for (uint32_t x = 0; x < dims[0]; ++x) {
                uint32_t i = x + dims[0] * (y + dims[1] * z);
                float d = cells[2 * i];
                sum += d * (origin[1] + ((float)y + .5f) * voxel[1]);
                weight += d;
            }
    return weight > 1e-9 ? sum / weight : 0;
}

static int physics(void) {
    SageFluidConfig c = gas_config();
    SageFluidWorld *w = sage_fluid_create(&c, NULL);
    CHECK(w);
    CHECK(sage_fluid_backend_has_gas(SAGE_FLUID_CPU_GAS));
    CHECK(!sage_fluid_backend_has_gas(SAGE_FLUID_CPU_PBF));
    SageFluidGasInfo info;
    CHECK(sage_fluid_gas_info(w, &info) == SAGE_OK);
    CHECK(info.dimensions[0] == 50 && info.dimensions[1] == 50 && info.dimensions[2] == 50);
    CHECK(fabsf(info.voxel_size_m[0] - .08f) < 1e-5f);
    CHECK(info.steps == 0 && info.active_blocks == 0);

    SageFluidParticle p = source(.0f, 900.0f);
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    CHECK(sage_fluid_emit(w, &p, 8) == SAGE_ERR_LIMIT);
    SageFluidGasSample s;
    CHECK(sage_fluid_gas_sample(w, p.position, &s) == SAGE_OK);
    CHECK(s.density == 0 && s.temperature_k > 0);

    for (int i = 0; i < 30; ++i) CHECK(sage_fluid_advance(w, c.fixed_dt, NULL, NULL, 0) == SAGE_OK);
    CHECK(sage_fluid_advance(w, NAN, NULL, NULL, 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_fluid_gas_info(w, &info) == SAGE_OK);
    CHECK(info.steps == 30);
    CHECK(info.active_blocks > 0);
    CHECK(sage_fluid_gas_sample(w, p.position, &s) == SAGE_OK);
    CHECK(s.density > .05f);
    CHECK(s.temperature_k > c.gas_ambient_temperature_k + 50);
    CHECK(info.active_blocks > 0);

    size_t cells = (size_t)info.dimensions[0] * info.dimensions[1] * info.dimensions[2];
    float *dense = (float *)malloc(cells * 2 * sizeof(float));
    CHECK(dense);
    CHECK(sage_fluid_gas_copy(w, dense, cells - 1) == SAGE_ERR_LIMIT);
    CHECK(sage_fluid_gas_copy(w, dense, cells) == SAGE_OK);
    {
        uint32_t idx = 25 + 50 * (25 + 50 * 25);
        SageFluidGasSample at;
        float pos[3] = {info.origin[0] + 25.5f * info.voxel_size_m[0],
                        info.origin[1] + 25.5f * info.voxel_size_m[1],
                        info.origin[2] + 25.5f * info.voxel_size_m[2]};
        CHECK(sage_fluid_gas_sample(w, pos, &at) == SAGE_OK);
        CHECK(fabsf(at.density - dense[2 * idx]) < 1e-4f);
        CHECK(fabsf(at.temperature_k - dense[2 * idx + 1]) < 1e-3f);
    }
    double early = centroid_y(dense, info.dimensions, info.origin, info.voxel_size_m);
    for (int i = 0; i < 120; ++i) CHECK(sage_fluid_advance(w, c.fixed_dt, NULL, NULL, 0) == SAGE_OK);
    CHECK(sage_fluid_gas_copy(w, dense, cells) == SAGE_OK);
    double late = centroid_y(dense, info.dimensions, info.origin, info.voxel_size_m);
    SageFluidStats stats;
    sage_fluid_stats(w, &stats);
    CHECK(stats.backend == SAGE_FLUID_CPU_GAS);
    CHECK(stats.active_blocks > 0 && stats.max_temperature_k > c.gas_ambient_temperature_k);
    CHECK(late > early + .02);
    printf("gas buoyancy centroid y %.4f -> %.4f m, %u active blocks, %.1f K max\n", early, late,
           stats.active_blocks, stats.max_temperature_k);
    free(dense);
    sage_fluid_destroy(w);
    return 0;
}

static int wind(void) {
    SageFluidConfig c = gas_config();
    SageFluidWorld *w = sage_fluid_create(&c, NULL);
    CHECK(w);
    SageFluidParticle p = source(0, 600);
    p.position[1] = .5f;
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    SageWeatherState weather;
    memset(&weather, 0, sizeof(weather));
    weather.wind_dir[0] = 1;
    weather.wind_speed_mps = 12;
    for (int i = 0; i < 90; ++i)
        CHECK(sage_fluid_advance(w, c.fixed_dt, &weather, NULL, 0) == SAGE_OK);
    SageFluidGasInfo info;
    CHECK(sage_fluid_gas_info(w, &info) == SAGE_OK);
    size_t cells = (size_t)info.dimensions[0] * info.dimensions[1] * info.dimensions[2];
    float *dense = (float *)malloc(cells * 2 * sizeof(float));
    CHECK(dense);
    CHECK(sage_fluid_gas_copy(w, dense, cells) == SAGE_OK);
    double sx = 0, sw = 0;
    for (uint32_t z = 0; z < info.dimensions[2]; ++z)
        for (uint32_t y = 0; y < info.dimensions[1]; ++y)
            for (uint32_t x = 0; x < info.dimensions[0]; ++x) {
                uint32_t i = x + info.dimensions[0] * (y + info.dimensions[1] * z);
                sx += dense[2 * i] * (info.origin[0] + ((float)x + .5f) * info.voxel_size_m[0]);
                sw += dense[2 * i];
            }
    CHECK(sw > 0);
    printf("gas wind centroid x %.4f m\n", sx / sw);
    CHECK(sx / sw > .15);
    free(dense);
    sage_fluid_destroy(w);
    return 0;
}

static int collider(void) {
    SageFluidConfig c = gas_config();
    c.gas_dimensions[0] = c.gas_dimensions[1] = c.gas_dimensions[2] = 16;
    SageFluidWorld *w = sage_fluid_create(&c, NULL);
    CHECK(w);
    SageFluidParticle p = source(.8f, 700);
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    /* Use an SDF so the internal thread-safe collider path is exercised. */
    float distances[8] = {-1, -1, 1, 1, -1, -1, 1, 1};
    SagePhysMeshSdf sdf;
    memset(&sdf, 0, sizeof(sdf));
    sdf.dim_x = sdf.dim_y = sdf.dim_z = 2;
    sdf.voxel_size_m = 2;
    sdf.distances = distances;
    for (int k = 0; k < 3; ++k) {
        sdf.aabb_min[k] = -1;
        sdf.aabb_max[k] = 1;
    }
    SageFluidSdfCollider sc;
    SageFluidCollider col;
    memset(&sc, 0, sizeof(sc));
    sc.sdf = &sdf;
    sc.scale = 1.0f; /* Plane at y=0 spanning [-1,1]^2 */
    sc.velocity[1] = .5f;
    col.context = &sc;
    col.distance = sage_fluid_mesh_distance;
    col.reaction = NULL;
    for (int i = 0; i < 60; ++i) CHECK(sage_fluid_advance(w, c.fixed_dt, NULL, &col, 1) == SAGE_OK);
    SageFluidGasInfo info;
    CHECK(sage_fluid_gas_info(w, &info) == SAGE_OK);
    size_t cells = (size_t)info.dimensions[0] * info.dimensions[1] * info.dimensions[2];
    float *dense = (float *)malloc(cells * 2 * sizeof(float));
    CHECK(dense);
    CHECK(sage_fluid_gas_copy(w, dense, cells) == SAGE_OK);
    /* The central column at y <= 0 lies inside the solid: empty and moving up. */
    {
        uint32_t x = info.dimensions[0] / 2, z = info.dimensions[2] / 2;
        uint32_t ycell = (uint32_t)((0.0 - info.origin[1]) / info.voxel_size_m[1] - .5f);
        uint32_t i = x + info.dimensions[0] * (ycell + info.dimensions[1] * z);
        float pos[3] = {info.origin[0] + ((float)x + .5f) * info.voxel_size_m[0],
                        info.origin[1] + ((float)ycell + .5f) * info.voxel_size_m[1],
                        info.origin[2] + ((float)z + .5f) * info.voxel_size_m[2]};
        SageFluidGasSample s;
        CHECK(dense[2 * i] == 0);
        CHECK(sage_fluid_gas_sample(w, pos, &s) == SAGE_OK);
        CHECK(fabsf(s.velocity[1] - .5f) < 1e-3f);
        /* Hot smoke is still alive above the solid. */
        pos[1] = info.origin[1] + 11.5f * info.voxel_size_m[1];
        CHECK(sage_fluid_gas_sample(w, pos, &s) == SAGE_OK);
        CHECK(s.temperature_k > info.ambient_temperature_k);
    }
    free(dense);
    sage_fluid_destroy(w);
    return 0;
}

static int determinism(void) {
    SageFluidConfig c = gas_config();
    c.capacity = 4;
    c.gas_dimensions[0] = c.gas_dimensions[1] = c.gas_dimensions[2] = 20;
    SageJobPoolConfig jc = {3};
    SageJobPool *jobs = sage_jobs_create(&jc);
    CHECK(jobs);
    SageFluidConfig a = c, b = c;
    b.jobs = jobs;
    SageFluidWorld *wa = sage_fluid_create(&a, NULL);
    SageFluidWorld *wb = sage_fluid_create(&b, NULL);
    CHECK(wa && wb);
    SageFluidParticle p[4];
    for (int i = 0; i < 4; ++i) {
        p[i] = source(-.5f + .25f * (float)i, 800);
        p[i].position[0] = -.2f + .13f * (float)i;
        p[i].velocity[0] = .4f;
    }
    CHECK(sage_fluid_emit(wa, p, 4) == SAGE_OK);
    CHECK(sage_fluid_emit(wb, p, 4) == SAGE_OK);
    SageWeatherState weather;
    memset(&weather, 0, sizeof(weather));
    weather.wind_dir[0] = .8f;
    weather.wind_dir[1] = .2f;
    weather.wind_speed_mps = 4;
    weather.rain_intensity = .2f;
    for (int i = 0; i < 45; ++i) {
        CHECK(sage_fluid_advance(wa, a.fixed_dt, &weather, NULL, 0) == SAGE_OK);
        CHECK(sage_fluid_advance(wb, b.fixed_dt, &weather, NULL, 0) == SAGE_OK);
    }
    SageFluidGasInfo info;
    CHECK(sage_fluid_gas_info(wa, &info) == SAGE_OK);
    size_t cells = (size_t)info.dimensions[0] * info.dimensions[1] * info.dimensions[2];
    float *da = (float *)malloc(cells * 2 * sizeof(float));
    float *db = (float *)malloc(cells * 2 * sizeof(float));
    CHECK(da && db);
    CHECK(sage_fluid_gas_copy(wa, da, cells) == SAGE_OK);
    CHECK(sage_fluid_gas_copy(wb, db, cells) == SAGE_OK);
    CHECK(memcmp(da, db, cells * 2 * sizeof(float)) == 0);
    free(da);
    free(db);
    sage_fluid_destroy(wa);
    sage_fluid_destroy(wb);
    sage_jobs_destroy(jobs);
    return 0;
}

static int limits(void) {
    SageFluidConfig c = gas_config();
    c.memory_budget_bytes = 4096;
    CHECK(!sage_fluid_create(&c, NULL));
    c = gas_config();
    c.gas_dimensions[0] = 4;
    c.gas_dimensions[1] = 4;
    c.gas_dimensions[2] = 4;
    c.memory_budget_bytes = 8u * 1024u * 1024u;
    SageFluidWorld *w = sage_fluid_create(&c, NULL);
    CHECK(w);
    SageFluidStats stats;
    sage_fluid_stats(w, &stats);
    CHECK(stats.allocated_bytes <= c.memory_budget_bytes);
    CHECK(stats.gpu_bytes == 0);
    CHECK(sage_fluid_gas_copy(w, NULL, 100) != SAGE_OK);
    float buffer[2 * 4 * 4 * 4];
    CHECK(sage_fluid_gas_copy(w, buffer, 2 * 4 * 4 * 4) == SAGE_OK);
    sage_fluid_destroy(w);
    /* 2D PBF worlds do not expose gas access. */
    c = sage_fluid_config_default();
    c.dimensions = 2;
    w = sage_fluid_create(&c, NULL);
    CHECK(w);
    SageFluidGasInfo info;
    CHECK(sage_fluid_gas_info(w, &info) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_fluid_gas_copy(w, buffer, 1) == SAGE_ERR_NOT_FOUND);
    sage_fluid_destroy(w);
    return 0;
}

static int allocations(void) {
    Heap heap = {0};
    SageAllocator a = {heap_alloc, heap_resize, heap_release, &heap};
    SageFluidConfig c = gas_config();
    SageFluidWorld *w;
    SageFluidStats stats;
    c.gas_dimensions[0] = c.gas_dimensions[1] = c.gas_dimensions[2] = 16;
    w = sage_fluid_create(&c, &a);
    CHECK(w);
    sage_fluid_stats(w, &stats);
    CHECK(stats.allocated_bytes == heap.live);
    {
        size_t calls = heap.calls;
        for (size_t fail = 1; fail <= calls; ++fail) {
            Heap h = {0};
            h.fail_at = fail;
            a.user_data = &h;
            CHECK(!sage_fluid_create(&c, &a));
            CHECK(h.live == 0);
        }
        a.user_data = &heap;
    }
    sage_fluid_destroy(w);
    CHECK(heap.live == 0);
    return 0;
}

int main(void) {
    if (physics() || wind() || collider() || determinism() || limits() || allocations())
        return 1;
    puts("sage_fluid_gas_test PASSED");
    return 0;
}
