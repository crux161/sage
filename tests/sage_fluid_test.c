/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_fluid.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
typedef struct Heap {
    size_t calls, live, peak, fail_at;
} Heap;
typedef union Header {
    size_t size;
    long double align;
} Header;
static void *alloc(size_t n, void *raw) {
    Heap *h = raw;
    if (++h->calls == h->fail_at)
        return NULL;
    Header *p = malloc(sizeof(*p) + n);
    if (!p)
        return NULL;
    p->size = n;
    h->live += n;
    if (h->live > h->peak)
        h->peak = h->live;
    return p + 1;
}
static void release(void *p, void *raw) {
    if (p) {
        Heap *h = raw;
        Header *a = (Header *)p - 1;
        h->live -= a->size;
        free(a);
    }
}
static void *resize(void *p, size_t n, void *raw) {
    (void)p;
    (void)n;
    (void)raw;
    return NULL;
}
static void fill(SageFluidParticle *p, uint32_t count, float spacing) {
    memset(p, 0, count * sizeof(*p));
    for (uint32_t i = 0; i < count; ++i) {
        p[i].position[0] = ((int)(i % 8) - 4) * spacing;
        p[i].position[1] = .3f + (i / 8 % 8) * spacing;
        p[i].position[2] = ((int)(i / 64) - 4) * spacing;
        p[i].temperature_k = 293;
    }
}
typedef struct Plane {
    float height, speed, impulse;
} Plane;
static float plane(void *raw, const float p[3], float n[3], float v[3]) {
    Plane *c = raw;
    n[1] = 1;
    v[1] = c->speed;
    return p[1] - c->height;
}
static void reaction(void *raw, const float p[3], const float impulse[3]) {
    (void)p;
    ((Plane *)raw)->impulse += impulse[1];
}
static int constraints(void) {
    Heap heap = {0};
    SageAllocator a = {alloc, resize, release, &heap};
    SageFluidConfig c = sage_fluid_config_default();
    c.capacity = 512;
    c.gravity[1] = 0;
    for (int k = 0; k < 3; ++k) {
        c.bounds_min[k] = -100;
        c.bounds_max[k] = 100;
    }
    c.properties.surface_tension_npm = 0;
    c.properties.dynamic_viscosity_pas = 0;
    SageFluidWorld *w = sage_fluid_create(&c, &a);
    CHECK(w);
    size_t calls = heap.calls;
    SageFluidParticle p[512];
    fill(p, 512, c.spacing_m * .8f);
    CHECK(sage_fluid_emit(w, p, 512) == SAGE_OK);
    CHECK(sage_fluid_emit(w, p, 1) == SAGE_ERR_LIMIT);
    CHECK(sage_fluid_advance(w, c.fixed_dt, NULL, NULL, 0) == SAGE_OK);
    SageFluidStats stats;
    sage_fluid_stats(w, &stats);
    float first = stats.max_density_error;
    for (int i = 0; i < 30; ++i)
        CHECK(sage_fluid_advance(w, c.fixed_dt, NULL, NULL, 0) == SAGE_OK);
    sage_fluid_stats(w, &stats);
    CHECK(heap.calls == calls);
    CHECK(stats.allocated_bytes == heap.live);
    CHECK(stats.max_density_error < .08f);
    CHECK(stats.max_density_error < first);
    uint32_t n;
    const SageFluidParticle *ps = sage_fluid_particles(w, &n);
    double com[3] = {0}, before[3] = {0};
    CHECK(n == 512);
    for (uint32_t i = 0; i < n; ++i)
        for (int k = 0; k < 3; ++k) {
            CHECK(isfinite(ps[i].position[k]));
            com[k] += ps[i].position[k];
            before[k] += p[i].position[k];
        }
    for (int k = 0; k < 3; ++k) {
        printf("com[%d] drift %.9g\n", k, (com[k] - before[k]) / 512);
        CHECK(fabs(com[k] - before[k]) / 512 < 1e-4);
    }
    printf("PBF compression residual %.5f -> %.5f; %llu bytes, no step "
           "allocations\n",
           first, stats.max_density_error, (unsigned long long)stats.allocated_bytes);
    sage_fluid_destroy(w);
    CHECK(heap.live == 0);
    /* Every allocation failure unwinds all preceding storage. */
    for (size_t fail = 1; fail <= calls; ++fail) {
        memset(&heap, 0, sizeof(heap));
        heap.fail_at = fail;
        CHECK(sage_fluid_create(&c, &a) == NULL);
        CHECK(heap.live == 0);
    }
    c.capacity = 32768;
    memset(&heap, 0, sizeof(heap));
    w = sage_fluid_create(&c, &a);
    CHECK(w);
    CHECK(heap.live <= SAGE_FLUID_MEMORY_LIMIT);
    sage_fluid_destroy(w);
    CHECK(!heap.live);
    c.memory_budget_bytes = 1024;
    CHECK(!sage_fluid_create(&c, NULL));
    c = sage_fluid_config_default();
    c.spacing_m = NAN;
    CHECK(!sage_fluid_create(&c, NULL));
    c = sage_fluid_config_default();
    c.backend = SAGE_FLUID_NVFLOW;
    CHECK(!sage_fluid_create(&c, NULL));
    return 0;
}
static int deterministic(void) {
    SageFluidConfig a = sage_fluid_config_default();
    a.capacity = 512;
    SageJobPoolConfig jc = {3};
    SageJobPool *jobs = sage_jobs_create(&jc);
    CHECK(jobs);
    SageFluidConfig b = a;
    b.jobs = jobs;
    SageFluidWorld *wa = sage_fluid_create(&a, NULL);
    SageFluidWorld *wb = sage_fluid_create(&b, NULL);
    CHECK(wa && wb);
    SageFluidParticle p[512];
    fill(p, 512, a.spacing_m);
    CHECK(sage_fluid_emit(wa, p, 512) == SAGE_OK);
    CHECK(sage_fluid_emit(wb, p, 512) == SAGE_OK);
    Plane floor = {0};
    SageFluidCollider collider = {&floor, plane, NULL};
    for (int i = 0; i < 120; ++i) {
        CHECK(sage_fluid_advance(wa, a.fixed_dt, NULL, &collider, 1) == SAGE_OK);
        CHECK(sage_fluid_advance(wb, b.fixed_dt, NULL, &collider, 1) == SAGE_OK);
    }
    uint32_t na, nb;
    const SageFluidParticle *pa = sage_fluid_particles(wa, &na);
    const SageFluidParticle *pb = sage_fluid_particles(wb, &nb);
    CHECK(na == nb);
    CHECK(!memcmp(pa, pb, na * sizeof(*pa)));
    for (uint32_t i = 0; i < na; ++i)
        CHECK(pa[i].position[1] >= a.spacing_m * .45f - 1e-5f);
    sage_fluid_destroy(wa);
    sage_fluid_destroy(wb);
    sage_jobs_destroy(jobs);
    return 0;
}
static int coupling(void) {
    SageFluidConfig c = sage_fluid_config_default();
    c.capacity = 4;
    c.gravity[1] = 0;
    c.contact_friction = 1;
    SageFluidWorld *w = sage_fluid_create(&c, NULL);
    CHECK(w);
    SageFluidParticle p = {0};
    p.position[1] = c.spacing_m * .45f;
    p.velocity[1] = -1;
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    Plane floor = {0, .2f, 0};
    SageFluidCollider col = {&floor, plane, reaction};
    CHECK(sage_fluid_advance(w, c.fixed_dt, NULL, &col, 1) == SAGE_OK);
    uint32_t count;
    const SageFluidParticle *out = sage_fluid_particles(w, &count);
    CHECK(fabsf(out[0].velocity[1] - .2f) < 1e-5f);
    CHECK(floor.impulse < 0);
    CHECK(sage_fluid_advance(w, NAN, NULL, NULL, 0) == SAGE_ERR_ARGUMENT);
    SageWeatherState weather = {0};
    weather.wind_dir[0] = 1;
    weather.wind_speed_mps = 10;
    weather.rain_intensity = .5f;
    CHECK(sage_fluid_advance(w, c.fixed_dt, &weather, NULL, 0) == SAGE_OK);
    out = sage_fluid_particles(w, &count);
    CHECK(out[0].velocity[0] > 0);
    weather.wind_speed_mps = NAN;
    CHECK(sage_fluid_advance(w, c.fixed_dt, &weather, NULL, 0) == SAGE_ERR_ARGUMENT);
    sage_fluid_destroy(w);
    /* Actual M19 SDF sampler + rotated, scaled moving-body adapter. */
    float grid[8] = {-.5f, -.5f, .5f, .5f, -.5f, -.5f, .5f, .5f};
    SagePhysMeshSdf sdf = {0};
    sdf.dim_x = sdf.dim_y = sdf.dim_z = 2;
    sdf.voxel_size_m = 1;
    sdf.aabb_max[0] = sdf.aabb_max[1] = sdf.aabb_max[2] = 1;
    sdf.distances = grid;
    SageFluidSdfCollider sc = {0};
    sc.sdf = &sdf;
    sc.scale = 2;
    sc.translation[0] = 3;
    sc.rotation[2] = sc.rotation[3] = sqrtf(.5f);
    sc.velocity[0] = 1;
    sc.angular_velocity[2] = 2;
    float pos[3] = {1.5f, 1, 1}, normal[3] = {0}, v[3] = {0};
    float d = sage_fluid_mesh_distance(&sc, pos, normal, v);
    CHECK(fabsf(d - .5f) < 1e-4f);
    CHECK(normal[0] < -.99f);
    CHECK(fabsf(v[0] + 1) < 1e-5f);
    CHECK(fabsf(v[1] + 3) < 1e-5f);
    c.dimensions = 2;
    w = sage_fluid_create(&c, NULL);
    CHECK(w);
    p.position[2] = .3f;
    p.velocity[2] = 2;
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    CHECK(sage_fluid_advance(w, .1f, NULL, NULL, 0) == SAGE_OK);
    out = sage_fluid_particles(w, &count);
    CHECK(out[0].position[2] == 0 && out[0].velocity[2] == 0);
    SageFluidStats stats;
    sage_fluid_stats(w, &stats);
    CHECK(stats.last_substeps == 8 && stats.dropped_seconds > 0);
    sage_fluid_destroy(w);
    return 0;
}
static int coincident(void){
    SageFluidConfig c=sage_fluid_config_default();c.capacity=16;c.gravity[1]=0;SageFluidParticle p[16];memset(p,0,sizeof(p));SageFluidWorld* w=sage_fluid_create(&c,NULL);CHECK(w);CHECK(sage_fluid_emit(w,p,16)==SAGE_OK);
    for(int k=0;k<10;++k)CHECK(sage_fluid_advance(w,c.fixed_dt,NULL,NULL,0)==SAGE_OK);
    uint32_t n;const SageFluidParticle* result=sage_fluid_particles(w,&n);float spread=0;for(uint32_t i=0;i<n;++i)for(int k=0;k<3;++k){CHECK(isfinite(result[i].position[k]));spread+=fabsf(result[i].position[k]);}CHECK(spread>.1f);sage_fluid_destroy(w);return 0;
}
int main(void) {
    if (constraints() || deterministic() || coupling() || coincident())
        return 1;
    puts("sage_fluid_test PASSED");
    return 0;
}
