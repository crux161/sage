/* SPDX-License-Identifier: Apache-2.0 */
/* M27 pressure portfolio. Included by sage_flow.c after the M26 MAC helpers. */

typedef struct FlowComplex {
    double re, im;
} FlowComplex;

static int flow_power_of_two(uint32_t n) {
    return n && !(n & (n - 1u));
}

static SageResult flow_pressure_config_validate(const SageFlowPressureSolverConfig *input,
                                                SageFlowPressureSolverConfig *out) {
    SageFlowPressureSolverConfig c;
    if (!input || input->abi_version != SAGE_FLOW_PRESSURE_SOLVER_ABI_VERSION)
        return SAGE_ERR_ARGUMENT;
    c = *input;
    if (c.method < SAGE_FLOW_PRESSURE_JACOBI || c.method > SAGE_FLOW_PRESSURE_FFT ||
        !isfinite(c.tolerance) || c.tolerance <= 0.0f || c.tolerance > 1.0f ||
        !isfinite(c.sor_omega) ||
        (c.sor_omega != 0.0f && (c.sor_omega <= 1.0f || c.sor_omega >= 2.0f)))
        return SAGE_ERR_ARGUMENT;
    if (!c.max_iterations) c.max_iterations = 400u;
    if (c.max_iterations > 1000000u || c.stagnation_window > 1000000u)
        return SAGE_ERR_LIMIT;
    if (!!c.face_coeff_u != !!c.face_coeff_v ||
        !!c.face_coeff_u != !!c.face_coeff_w) return SAGE_ERR_ARGUMENT;
    if (out) *out = c;
    return SAGE_OK;
}

static double flow_pressure_u_weight(const SageFlowGrid *g,
                                     const SageFlowPressureSolverConfig *cfg, size_t id) {
    return g->u_open[id] ? (cfg->face_coeff_u ? cfg->face_coeff_u[id] : 1.0) : 0.0;
}
static double flow_pressure_v_weight(const SageFlowGrid *g,
                                     const SageFlowPressureSolverConfig *cfg, size_t id) {
    return g->v_open[id] ? (cfg->face_coeff_v ? cfg->face_coeff_v[id] : 1.0) : 0.0;
}
static double flow_pressure_w_weight(const SageFlowGrid *g,
                                     const SageFlowPressureSolverConfig *cfg, size_t id) {
    return g->w_open[id] ? (cfg->face_coeff_w ? cfg->face_coeff_w[id] : 1.0) : 0.0;
}

static SageResult flow_pressure_coeff_validate(const SageFlowGrid *g,
                                               const SageFlowPressureSolverConfig *cfg) {
    size_t i, uc, vc, wc;
    uint32_t x, y, z;
    if (!cfg->face_coeff_u) return SAGE_OK;
    uc = (size_t)(g->nx + 1u) * g->ny * g->nz;
    vc = (size_t)g->nx * (g->ny + 1u) * g->nz;
    wc = (size_t)g->nx * g->ny * (g->nz + 1u);
    for (i = 0; i < uc; ++i)
        if (!isfinite(cfg->face_coeff_u[i]) || cfg->face_coeff_u[i] < 0.0f)
            return SAGE_ERR_ARGUMENT;
    for (i = 0; i < vc; ++i)
        if (!isfinite(cfg->face_coeff_v[i]) || cfg->face_coeff_v[i] < 0.0f)
            return SAGE_ERR_ARGUMENT;
    for (i = 0; i < wc; ++i)
        if (!isfinite(cfg->face_coeff_w[i]) || cfg->face_coeff_w[i] < 0.0f)
            return SAGE_ERR_ARGUMENT;
    if (!flow_periodic(g)) return SAGE_OK;
    for (z = 0; z < g->nz; ++z) for (y = 0; y < g->ny; ++y)
        if (cfg->face_coeff_u[u_index(g, (int32_t)g->nx, (int32_t)y, (int32_t)z)] !=
            cfg->face_coeff_u[u_index(g, 0, (int32_t)y, (int32_t)z)]) return SAGE_ERR_ARGUMENT;
    for (z = 0; z < g->nz; ++z) for (x = 0; x < g->nx; ++x)
        if (cfg->face_coeff_v[v_index(g, (int32_t)x, (int32_t)g->ny, (int32_t)z)] !=
            cfg->face_coeff_v[v_index(g, (int32_t)x, 0, (int32_t)z)]) return SAGE_ERR_ARGUMENT;
    for (y = 0; y < g->ny; ++y) for (x = 0; x < g->nx; ++x)
        if (cfg->face_coeff_w[w_index(g, (int32_t)x, (int32_t)y, (int32_t)g->nz)] !=
            cfg->face_coeff_w[w_index(g, (int32_t)x, (int32_t)y, 0)]) return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}

/* The same open-face 7-point operator as flow_poisson_apply_internal, in double. */
static void flow_pressure_apply64(const SageFlowGrid *g,
                                  const SageFlowPressureSolverConfig *cfg,
                                  const double *p, double *out) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int per = flow_periodic(g);
    const double inv_dx2 = 1.0 / ((double)g->dx * (double)g->dx);
    int32_t i, j, k;
    for (k = 0; k < nz; ++k) for (j = 0; j < ny; ++j) for (i = 0; i < nx; ++i) {
        const size_t c = c_index(g, i, j, k);
        const int32_t im = per ? flow_wrap(i - 1, nx) : i - 1;
        const int32_t ip = per ? flow_wrap(i + 1, nx) : i + 1;
        const int32_t jm = per ? flow_wrap(j - 1, ny) : j - 1;
        const int32_t jp = per ? flow_wrap(j + 1, ny) : j + 1;
        const int32_t km = per ? flow_wrap(k - 1, nz) : k - 1;
        const int32_t kp = per ? flow_wrap(k + 1, nz) : k + 1;
        double sum = 0.0, weight;
        weight = flow_pressure_u_weight(g, cfg, u_index(g, i, j, k));
        if (weight > 0.0) sum += weight * (p[c_index(g, im, j, k)] - p[c]);
        weight = flow_pressure_u_weight(g, cfg, u_index(g, i + 1, j, k));
        if (weight > 0.0) sum += weight * (p[c_index(g, ip, j, k)] - p[c]);
        weight = flow_pressure_v_weight(g, cfg, v_index(g, i, j, k));
        if (weight > 0.0) sum += weight * (p[c_index(g, i, jm, k)] - p[c]);
        weight = flow_pressure_v_weight(g, cfg, v_index(g, i, j + 1, k));
        if (weight > 0.0) sum += weight * (p[c_index(g, i, jp, k)] - p[c]);
        weight = flow_pressure_w_weight(g, cfg, w_index(g, i, j, k));
        if (weight > 0.0) sum += weight * (p[c_index(g, i, j, km)] - p[c]);
        weight = flow_pressure_w_weight(g, cfg, w_index(g, i, j, k + 1));
        if (weight > 0.0) sum += weight * (p[c_index(g, i, j, kp)] - p[c]);
        out[c] = sum * inv_dx2;
    }
}

/* Row-major six-neighbor traversal. With periodicity the alias faces are
 * represented by the same wrapped cell pair and are not separate unknowns. */
static uint32_t flow_pressure_neighbors(const SageFlowGrid *g,
                                        const SageFlowPressureSolverConfig *cfg,
                                        size_t c, size_t out[6], double weights[6]) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t i = (int32_t)(c % g->nx);
    const int32_t j = (int32_t)((c / g->nx) % g->ny);
    const int32_t k = (int32_t)(c / ((size_t)g->nx * g->ny));
    const int per = flow_periodic(g);
    uint32_t n = 0;
    double weight;
    weight = flow_pressure_u_weight(g, cfg, u_index(g, i, j, k));
    if (weight > 0.0) { weights[n] = weight; out[n++] = c_index(g, per ? flow_wrap(i - 1, nx) : i - 1, j, k); }
    weight = flow_pressure_u_weight(g, cfg, u_index(g, i + 1, j, k));
    if (weight > 0.0) { weights[n] = weight; out[n++] = c_index(g, per ? flow_wrap(i + 1, nx) : i + 1, j, k); }
    weight = flow_pressure_v_weight(g, cfg, v_index(g, i, j, k));
    if (weight > 0.0) { weights[n] = weight; out[n++] = c_index(g, i, per ? flow_wrap(j - 1, ny) : j - 1, k); }
    weight = flow_pressure_v_weight(g, cfg, v_index(g, i, j + 1, k));
    if (weight > 0.0) { weights[n] = weight; out[n++] = c_index(g, i, per ? flow_wrap(j + 1, ny) : j + 1, k); }
    weight = flow_pressure_w_weight(g, cfg, w_index(g, i, j, k));
    if (weight > 0.0) { weights[n] = weight; out[n++] = c_index(g, i, j, per ? flow_wrap(k - 1, nz) : k - 1); }
    weight = flow_pressure_w_weight(g, cfg, w_index(g, i, j, k + 1));
    if (weight > 0.0) { weights[n] = weight; out[n++] = c_index(g, i, j, per ? flow_wrap(k + 1, nz) : k + 1); }
    return n;
}

/* Per-island compatibility removes the null-space RHS separately for each
 * disconnected component. Solid cells are never unknowns. */
static double flow_pressure_compatible_rhs(const SageFlowGrid *g,
                                           const SageFlowPressureSolverConfig *cfg, double *b,
                                           uint32_t *labels, uint32_t *queue) {
    const size_t cells = (size_t)g->nx * g->ny * g->nz;
    size_t seed;
    uint32_t component = 0;
    double removed2 = 0.0;
    for (seed = 0; seed < cells; ++seed) labels[seed] = UINT32_MAX;
    for (seed = 0; seed < cells; ++seed) {
        size_t head = 0, tail = 0, t;
        double sum = 0.0, mean;
        if (g->solid[seed]) { b[seed] = 0.0; continue; }
        if (labels[seed] != UINT32_MAX) continue;
        labels[seed] = component;
        queue[tail++] = (uint32_t)seed;
        while (head < tail) {
            size_t neighbors[6];
            double weights[6];
            uint32_t n, a;
            const size_t c = queue[head++];
            sum += b[c];
            n = flow_pressure_neighbors(g, cfg, c, neighbors, weights);
            for (a = 0; a < n; ++a) {
                const size_t next = neighbors[a];
                if (labels[next] == UINT32_MAX && !g->solid[next]) {
                    labels[next] = component;
                    queue[tail++] = (uint32_t)next;
                }
            }
        }
        mean = sum / (double)tail;
        removed2 += (double)tail * mean * mean;
        for (t = 0; t < tail; ++t) b[queue[t]] -= mean;
        component++;
    }
    return sqrt(removed2 / (double)cells);
}

static void flow_pressure_fix_gauge(size_t cells, double *p, double *scratch,
                                    uint32_t *labels, uint32_t *counts) {
    size_t c;
    for (c = 0; c < cells; ++c) { scratch[c] = 0.0; counts[c] = 0; }
    for (c = 0; c < cells; ++c) if (labels[c] != UINT32_MAX) {
        scratch[labels[c]] += p[c];
        counts[labels[c]]++;
    }
    for (c = 0; c < cells; ++c) {
        if (labels[c] != UINT32_MAX)
            p[c] -= scratch[labels[c]] / (double)counts[labels[c]];
        else p[c] = 0.0;
    }
}

static double flow_pressure_residual(const SageFlowGrid *g, const double *p,
                                     const SageFlowPressureSolverConfig *cfg,
                                     const double *b, double *scratch, double bnorm) {
    const size_t cells = (size_t)g->nx * g->ny * g->nz;
    size_t c;
    double r2 = 0.0;
    if (bnorm <= 1e-30) return 0.0;
    flow_pressure_apply64(g, cfg, p, scratch);
    for (c = 0; c < cells; ++c) {
        const double r = b[c] - scratch[c];
        r2 += r * r;
    }
    return sqrt(r2 / bnorm);
}

static void flow_fft_line(FlowComplex *data, size_t base, size_t stride,
                          uint32_t n, int inverse) {
    uint32_t i, j = 0, len;
    for (i = 1; i < n; ++i) {
        uint32_t bit = n >> 1;
        while (j & bit) { j ^= bit; bit >>= 1; }
        j ^= bit;
        if (i < j) {
            FlowComplex tmp = data[base + (size_t)i * stride];
            data[base + (size_t)i * stride] = data[base + (size_t)j * stride];
            data[base + (size_t)j * stride] = tmp;
        }
    }
    for (len = 2; len <= n; len <<= 1) {
        const double angle = (inverse ? 2.0 : -2.0) * 3.14159265358979323846 / len;
        const double wr = cos(angle), wi = sin(angle);
        for (i = 0; i < n; i += len) {
            double tr = 1.0, ti = 0.0;
            uint32_t h;
            for (h = 0; h < len / 2; ++h) {
                FlowComplex *a = &data[base + (size_t)(i + h) * stride];
                FlowComplex *b = &data[base + (size_t)(i + h + len / 2) * stride];
                const double br = b->re * tr - b->im * ti;
                const double bi = b->re * ti + b->im * tr;
                const double ar = a->re, ai = a->im;
                const double next_tr = tr * wr - ti * wi;
                ti = tr * wi + ti * wr;
                tr = next_tr;
                a->re = ar + br; a->im = ai + bi;
                b->re = ar - br; b->im = ai - bi;
            }
        }
    }
    if (inverse) for (i = 0; i < n; ++i) {
        data[base + (size_t)i * stride].re /= n;
        data[base + (size_t)i * stride].im /= n;
    }
}

static void flow_fft_3d(const SageFlowGrid *g, FlowComplex *data, int inverse) {
    uint32_t i, j, k;
    for (k = 0; k < g->nz; ++k) for (j = 0; j < g->ny; ++j)
        flow_fft_line(data, (size_t)g->nx * ((size_t)j + (size_t)g->ny * k),
                      1u, g->nx, inverse);
    for (k = 0; k < g->nz; ++k) for (i = 0; i < g->nx; ++i)
        flow_fft_line(data, (size_t)i + (size_t)g->nx * g->ny * k,
                      g->nx, g->ny, inverse);
    for (j = 0; j < g->ny; ++j) for (i = 0; i < g->nx; ++i)
        flow_fft_line(data, (size_t)i + (size_t)g->nx * j,
                      (size_t)g->nx * g->ny, g->nz, inverse);
}

SageFlowPressureSolverConfig sage_flow_pressure_solver_default(void) {
    SageFlowPressureSolverConfig c;
    c.abi_version = SAGE_FLOW_PRESSURE_SOLVER_ABI_VERSION;
    c.method = SAGE_FLOW_PRESSURE_PCG;
    c.max_iterations = 400u;
    c.tolerance = 1e-6f;
    c.sor_omega = 0.0f;
    c.stagnation_window = 0u;
    c.face_coeff_u = NULL;
    c.face_coeff_v = NULL;
    c.face_coeff_w = NULL;
    return c;
}

SageResult sage_flow_pressure_solver_set(SageFlowGrid *grid,
                                         const SageFlowPressureSolverConfig *config) {
    SageFlowPressureSolverConfig c;
    SageResult result;
    if (!grid) return SAGE_ERR_ARGUMENT;
    result = flow_pressure_config_validate(config, &c);
    if (result != SAGE_OK) return result;
    result = flow_pressure_coeff_validate(grid, &c);
    if (result != SAGE_OK) return result;
    if (c.method == SAGE_FLOW_PRESSURE_FFT && c.face_coeff_u)
        return SAGE_ERR_UNSUPPORTED;
    grid->pressure_warm_invalid = 1;
    grid->topology_epoch++;
    grid->pressure_solver = c;
    grid->pressure_portfolio_enabled = 1;
    return SAGE_OK;
}

SageResult sage_flow_pressure_apply_ex(SageFlowGrid *g, const float *pressure_in,
                                       float *out_ap,
                                       const SageFlowPressureSolverConfig *config) {
    SageFlowPressureSolverConfig cfg;
    SageResult status;
    size_t cells, c;
    double *p, *ap;
    if (!g || !pressure_in || !out_ap) return SAGE_ERR_ARGUMENT;
    status = flow_pressure_config_validate(config ? config : &g->pressure_solver, &cfg);
    if (status != SAGE_OK) return status;
    status = flow_pressure_coeff_validate(g, &cfg);
    if (status != SAGE_OK) return status;
    if (g->masks_dirty) flow_rebuild_masks(g);
    cells = (size_t)g->nx * g->ny * g->nz;
    p = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
    ap = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
    if (!p || !ap) {
        sage_free(&g->alloc, p);
        sage_free(&g->alloc, ap);
        return SAGE_ERR_NOMEM;
    }
    for (c = 0; c < cells; ++c) {
        if (!isfinite(pressure_in[c])) {
            sage_free(&g->alloc, p);
            sage_free(&g->alloc, ap);
            return SAGE_ERR_ARGUMENT;
        }
        p[c] = pressure_in[c];
    }
    flow_pressure_apply64(g, &cfg, p, ap);
    for (c = 0; c < cells; ++c) out_ap[c] = (float)ap[c];
    sage_free(&g->alloc, p);
    sage_free(&g->alloc, ap);
    return SAGE_OK;
}

SageResult sage_flow_pressure_solver_get(const SageFlowGrid *grid,
                                         SageFlowPressureSolverConfig *out_config) {
    if (!grid || !out_config) return SAGE_ERR_ARGUMENT;
    if (!grid->pressure_portfolio_enabled) return SAGE_ERR_NOT_FOUND;
    *out_config = grid->pressure_solver;
    return SAGE_OK;
}

SageResult sage_flow_pressure_last_report(const SageFlowGrid *grid,
                                          SageFlowPressureSolveReport *out_report) {
    if (!grid || !out_report) return SAGE_ERR_ARGUMENT;
    if (!grid->has_pressure_report) return SAGE_ERR_NOT_FOUND;
    *out_report = grid->last_pressure_report;
    return SAGE_OK;
}

SageResult sage_flow_pressure_solve_ex(SageFlowGrid *g, const float *rhs,
                                       const float *guess, float *out_pressure,
                                       const SageFlowPressureSolverConfig *config,
                                       SageFlowPressureSolveReport *out_report) {
    SageFlowPressureSolverConfig cfg;
    SageFlowPressureSolveReport report;
    SageResult status;
    size_t cells, c, scratch_bytes = 0;
    double *p = NULL, *b = NULL, *work = NULL, *r = NULL, *z = NULL, *d = NULL;
    uint32_t *labels = NULL, *queue = NULL;
    FlowComplex *spectrum = NULL;
    double bnorm = 0.0, residual = INFINITY, best = INFINITY;
    uint32_t checks_without_progress = 0, it;
    if (!g || !rhs || !out_pressure) return SAGE_ERR_ARGUMENT;
    status = flow_pressure_config_validate(config ? config : &g->pressure_solver, &cfg);
    if (status != SAGE_OK) return status;
    status = flow_pressure_coeff_validate(g, &cfg);
    if (status != SAGE_OK) return status;
    if (g->masks_dirty) flow_rebuild_masks(g);
    cells = (size_t)g->nx * g->ny * g->nz;
    memset(&report, 0, sizeof(report));
    report.abi_version = SAGE_FLOW_PRESSURE_SOLVER_ABI_VERSION;
    report.method = cfg.method;
    report.topology_epoch = g->topology_epoch;
    report.residual = INFINITY;
    if (cfg.method == SAGE_FLOW_PRESSURE_FFT) {
        if (cfg.face_coeff_u || !flow_periodic(g) || !flow_power_of_two(g->nx) ||
            !flow_power_of_two(g->ny) || !flow_power_of_two(g->nz)) {
            status = SAGE_ERR_UNSUPPORTED;
            goto done;
        }
        for (c = 0; c < cells; ++c) if (g->solid[c]) {
            status = SAGE_ERR_UNSUPPORTED;
            goto done;
        }
    } else if ((cfg.method == SAGE_FLOW_PRESSURE_RBGS ||
                cfg.method == SAGE_FLOW_PRESSURE_SOR) && flow_periodic(g) &&
               ((g->nx > 1u && (g->nx & 1u)) ||
                (g->ny > 1u && (g->ny & 1u)) ||
                (g->nz > 1u && (g->nz & 1u)))) {
        /* A periodic odd cycle is not two-colourable. */
        status = SAGE_ERR_UNSUPPORTED;
        goto done;
    }
    p = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
    b = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
    work = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
    if (cfg.method == SAGE_FLOW_PRESSURE_FFT)
        spectrum = (FlowComplex *)sage_calloc(&g->alloc, cells, sizeof(FlowComplex));
    else {
        labels = (uint32_t *)sage_calloc(&g->alloc, cells, sizeof(uint32_t));
        queue = (uint32_t *)sage_calloc(&g->alloc, cells, sizeof(uint32_t));
    }
    if (cfg.method == SAGE_FLOW_PRESSURE_PCG) {
        r = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
        z = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
        d = (double *)sage_calloc(&g->alloc, cells, sizeof(double));
    }
    scratch_bytes = cells * (3u * sizeof(double) +
                    (spectrum ? sizeof(FlowComplex) : 2u * sizeof(uint32_t)) +
                    (cfg.method == SAGE_FLOW_PRESSURE_PCG ? 3u * sizeof(double) : 0u));
    report.scratch_bytes = scratch_bytes;
    if (!p || !b || !work ||
        (cfg.method == SAGE_FLOW_PRESSURE_FFT ? !spectrum : (!labels || !queue)) ||
        (cfg.method == SAGE_FLOW_PRESSURE_PCG && (!r || !z || !d))) {
        status = SAGE_ERR_NOMEM;
        goto done;
    }
    for (c = 0; c < cells; ++c) {
        if (!isfinite(rhs[c]) || (guess &&
            !(g->pressure_warm_invalid && guess == g->pressure) && !isfinite(guess[c]))) {
            status = SAGE_ERR_ARGUMENT;
            goto done;
        }
        b[c] = rhs[c];
        p[c] = guess && !(g->pressure_warm_invalid && guess == g->pressure)
                   ? guess[c] : 0.0;
    }
    if (spectrum) {
        double mean = 0.0;
        for (c = 0; c < cells; ++c) mean += b[c];
        mean /= (double)cells;
        report.rhs_removed_l2 = (float)fabs(mean);
        for (c = 0; c < cells; ++c) b[c] -= mean;
    } else {
        report.rhs_removed_l2 = (float)flow_pressure_compatible_rhs(g, &cfg, b, labels, queue);
    }
    for (c = 0; c < cells; ++c) bnorm += b[c] * b[c];
    if (bnorm <= 1e-30) {
        memset(p, 0, cells * sizeof(double));
        residual = 0.0;
        report.converged = 1;
        goto finish;
    }

    residual = flow_pressure_residual(g, p, &cfg, b, work, bnorm);
    if (residual <= cfg.tolerance) { report.converged = 1; goto finish; }
    if (cfg.method == SAGE_FLOW_PRESSURE_FFT) {
        uint32_t i, j, k;
        const double inv_dx2 = 1.0 / ((double)g->dx * (double)g->dx);
        for (c = 0; c < cells; ++c) spectrum[c].re = b[c];
        flow_fft_3d(g, spectrum, 0);
        for (k = 0; k < g->nz; ++k) for (j = 0; j < g->ny; ++j)
            for (i = 0; i < g->nx; ++i) {
                const size_t id = c_index(g, (int32_t)i, (int32_t)j, (int32_t)k);
                const double lambda = 2.0 * inv_dx2 *
                    (cos(2.0 * 3.14159265358979323846 * i / g->nx) - 1.0 +
                     cos(2.0 * 3.14159265358979323846 * j / g->ny) - 1.0 +
                     cos(2.0 * 3.14159265358979323846 * k / g->nz) - 1.0);
                if (i == 0 && j == 0 && k == 0) {
                    spectrum[id].re = spectrum[id].im = 0.0;
                } else {
                    spectrum[id].re /= lambda;
                    spectrum[id].im /= lambda;
                }
            }
        flow_fft_3d(g, spectrum, 1);
        for (c = 0; c < cells; ++c) p[c] = spectrum[c].re;
        report.iterations = 1u;
        residual = flow_pressure_residual(g, p, &cfg, b, work, bnorm);
        report.converged = residual <= cfg.tolerance;
        goto finish;
    }

    if (cfg.method == SAGE_FLOW_PRESSURE_PCG) {
        double rz = 0.0;
        flow_pressure_apply64(g, &cfg, p, work);
        for (c = 0; c < cells; ++c) {
            size_t neighbors[6]; double weights[6], diagonal = 0.0;
            uint32_t a, n = flow_pressure_neighbors(g, &cfg, c, neighbors, weights);
            for (a = 0; a < n; ++a) if (neighbors[a] != c) diagonal += weights[a];
            diagonal /= (double)g->dx * (double)g->dx;
            r[c] = -b[c] + work[c];
            z[c] = diagonal > 0.0 ? r[c] / diagonal : 0.0;
            d[c] = z[c];
            rz += r[c] * z[c];
        }
        for (it = 1u; it <= cfg.max_iterations; ++it) {
            double denom = 0.0, next_rz = 0.0, alpha;
            flow_pressure_apply64(g, &cfg, d, work);
            for (c = 0; c < cells; ++c) denom -= d[c] * work[c];
            if (!(denom > 0.0) || !isfinite(denom)) break;
            alpha = rz / denom;
            for (c = 0; c < cells; ++c) {
                size_t neighbors[6]; double weights[6], diagonal = 0.0;
                uint32_t a, n = flow_pressure_neighbors(g, &cfg, c, neighbors, weights);
                for (a = 0; a < n; ++a) if (neighbors[a] != c) diagonal += weights[a];
                diagonal /= (double)g->dx * (double)g->dx;
                p[c] += alpha * d[c];
                r[c] += alpha * work[c];
                z[c] = diagonal > 0.0 ? r[c] / diagonal : 0.0;
                next_rz += r[c] * z[c];
            }
            report.iterations = it;
            if (it % FLOW_RESIDUAL_CHECK == 0u || it == cfg.max_iterations) {
                residual = flow_pressure_residual(g, p, &cfg, b, work, bnorm);
                if (residual <= cfg.tolerance) { report.converged = 1; break; }
                if (residual < best * 0.99) { best = residual; checks_without_progress = 0; }
                else if (cfg.stagnation_window && ++checks_without_progress >= cfg.stagnation_window) {
                    report.stagnated = 1; break;
                }
            }
            if (!(next_rz > 0.0) || !isfinite(next_rz)) {
                residual = flow_pressure_residual(g, p, &cfg, b, work, bnorm);
                report.converged = residual <= cfg.tolerance;
                break;
            }
            {
                const double beta = next_rz / rz;
                for (c = 0; c < cells; ++c) d[c] = z[c] + beta * d[c];
                rz = next_rz;
            }
        }
        goto finish;
    }

    /* Damped Jacobi or in-place two-colour Gauss-Seidel/SOR. Each colour's
     * completed sweep is visible before the next; no cross-colour races. */
    for (it = 1u; it <= cfg.max_iterations; ++it) {
        const uint32_t colours = cfg.method == SAGE_FLOW_PRESSURE_JACOBI ? 1u : 2u;
        uint32_t max_dim = g->nx > g->ny ? g->nx : g->ny;
        double sor_omega = cfg.sor_omega;
        uint32_t colour;
        if (g->nz > max_dim) max_dim = g->nz;
        if (sor_omega == 0.0) {
            sor_omega = 2.0 / (1.0 + sin(3.14159265358979323846 / max_dim));
            if (sor_omega > 1.9) sor_omega = 1.9;
            if (sor_omega < 1.01) sor_omega = 1.01;
        }
        for (colour = 0; colour < colours; ++colour) {
            int32_t i, j, k;
            for (k = 0; k < (int32_t)g->nz; ++k)
                for (j = 0; j < (int32_t)g->ny; ++j)
                    for (i = 0; i < (int32_t)g->nx; ++i) {
                        const size_t id = c_index(g, i, j, k);
                        uint32_t n;
                        size_t neighbors[6];
                        double weights[6];
                        uint32_t a;
                        double sum = 0.0, diagonal = 0.0, candidate, omega;
                        n = flow_pressure_neighbors(g, &cfg, id, neighbors, weights);
                        if (!n) {
                            if (colours == 1u) work[id] = p[id];
                            continue;
                        }
                        if (colours == 2u && ((i + j + k) & 1) != (int)colour)
                            continue;
                        for (a = 0; a < n; ++a) {
                            if (neighbors[a] == id) continue;
                            sum += weights[a] * p[neighbors[a]];
                            diagonal += weights[a];
                        }
                        if (diagonal <= 0.0) {
                            if (colours == 1u) work[id] = p[id];
                            continue;
                        }
                        candidate = (sum - b[id] * (double)g->dx * (double)g->dx) / diagonal;
                        if (cfg.method == SAGE_FLOW_PRESSURE_JACOBI) omega = 2.0 / 3.0;
                        else if (cfg.method == SAGE_FLOW_PRESSURE_RBGS) omega = 1.0;
                        else omega = sor_omega;
                        if (colours == 1u) work[id] = p[id] + omega * (candidate - p[id]);
                        else p[id] += omega * (candidate - p[id]);
                    }
        }
        if (colours == 1u) { double *tmp = p; p = work; work = tmp; }
        report.iterations = it;
        if (it % FLOW_RESIDUAL_CHECK == 0u || it == cfg.max_iterations) {
            residual = flow_pressure_residual(g, p, &cfg, b, work, bnorm);
            if (residual <= cfg.tolerance) { report.converged = 1; break; }
            if (residual < best * 0.99) { best = residual; checks_without_progress = 0; }
            else if (cfg.stagnation_window && ++checks_without_progress >= cfg.stagnation_window) {
                report.stagnated = 1; break;
            }
        }
    }

finish:
    if (labels) flow_pressure_fix_gauge(cells, p, work, labels, queue);
    else {
        double mean = 0.0;
        for (c = 0; c < cells; ++c) mean += p[c];
        mean /= (double)cells;
        for (c = 0; c < cells; ++c) p[c] -= mean;
    }
    for (c = 0; c < cells; ++c) out_pressure[c] = (float)p[c];
    if (out_pressure == g->pressure) g->pressure_warm_invalid = 0;
    if (!isfinite(residual)) residual = flow_pressure_residual(g, p, &cfg, b, work, bnorm);
    report.residual = (float)residual;
    status = report.converged ? SAGE_OK : SAGE_ERR_LIMIT;
done:
    g->last_pressure_report = report;
    g->has_pressure_report = 1;
    if (out_report) *out_report = report;
    sage_free(&g->alloc, p);
    sage_free(&g->alloc, b);
    sage_free(&g->alloc, work);
    sage_free(&g->alloc, r);
    sage_free(&g->alloc, z);
    sage_free(&g->alloc, d);
    sage_free(&g->alloc, labels);
    sage_free(&g->alloc, queue);
    sage_free(&g->alloc, spectrum);
    return status;
}
