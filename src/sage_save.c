/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_save.h"
#include "sage/sage_asset.h"
#include <stdlib.h>
#include <string.h>
#define HDR 48u
#define ROW 40u
struct SageSave {
    SageAllocator a;
    SageSaveConfig cfg;
    SageSaveParticipant *p;
    uint32_t count;
    int busy;
};
static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t u64(const uint8_t *p) {
    return u32(p) | (uint64_t)u32(p + 4) << 32;
}
static void w32(uint8_t *p, uint32_t v) {
    uint32_t i;
    for (i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (i * 8));
}
static void w64(uint8_t *p, uint64_t v) {
    w32(p, (uint32_t)v);
    w32(p + 4, (uint32_t)(v >> 32));
}
static SageGuid guid(const uint8_t *p) {
    SageGuid g;
    g.lo = u64(p);
    g.hi = u64(p + 8);
    return g;
}
static int cmp(const void *a, const void *b) {
    return sage_guid_compare(((const SageSaveParticipant *)a)->id,
                             ((const SageSaveParticipant *)b)->id);
}
SageSaveConfig sage_save_config_default(void) {
    SageSaveConfig c;
    c.max_participants = 32;
    c.max_bytes = 64u * 1024u * 1024u;
    return c;
}
SageSave *sage_save_create(const SageSaveConfig *config, const SageAllocator *a) {
    SageSaveConfig c = config ? *config : sage_save_config_default();
    SageSave *s;
    if (!c.max_participants || c.max_participants > 256 || c.max_bytes < HDR ||
        c.max_bytes > UINT32_MAX)
        return NULL;
    s = (SageSave *)sage_calloc(a, 1, sizeof(*s));
    if (!s)
        return NULL;
    s->a = a ? *a : sage_allocator_default();
    s->cfg = c;
    s->p = (SageSaveParticipant *)sage_calloc(&s->a, c.max_participants, sizeof(*s->p));
    if (!s->p) {
        sage_free(&s->a, s);
        return NULL;
    }
    return s;
}
SageResult sage_save_destroy(SageSave *s) {
    SageAllocator a;
    if (!s)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    a = s->a;
    sage_free(&a, s->p);
    sage_free(&a, s);
    return SAGE_OK;
}
SageResult sage_save_register(SageSave *s, const SageSaveParticipant *p) {
    uint32_t i;
    if (!s || !p || sage_guid_is_null(p->id) || !p->version || p->version > 65535 ||
        (p->flags & ~SAGE_SAVE_OPTIONAL) || !p->max_bytes || p->max_bytes > s->cfg.max_bytes ||
        !p->capture || !p->prepare || !p->commit || !p->discard)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    if (s->count == s->cfg.max_participants)
        return SAGE_ERR_LIMIT;
    for (i = 0; i < s->count; i++)
        if (sage_guid_equal(s->p[i].id, p->id))
            return SAGE_ERR_ARGUMENT;
    s->p[s->count++] = *p;
    qsort(s->p, s->count, sizeof(*s->p), cmp);
    return SAGE_OK;
}
SageResult sage_save_unregister(SageSave *s, SageGuid id) {
    uint32_t i;
    if (!s)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    for (i = 0; i < s->count; i++)
        if (sage_guid_equal(id, s->p[i].id)) {
            memmove(s->p + i, s->p + i + 1, (s->count - i - 1) * sizeof(*s->p));
            s->count--;
            return SAGE_OK;
        }
    return SAGE_ERR_NOT_FOUND;
}
/* Structure validation is independent of registrations, so a damaged newest
 * slot falls back, whereas an unsupported game schema fails without rollback. */
static SageResult valid(const uint8_t *b, size_t n, uint32_t max_count) {
    uint32_t count, i;
    size_t off = HDR;
    SageGuid prev = sage_guid_null();
    if (!b || n < HDR || memcmp(b, "SAGESAV2", 8) || u64(b + 24) != n || !u64(b + 16) ||
        u32(b + 36) != sage_crc32(b, 36) || u64(b + 40) ||
        u32(b + 32) != sage_crc32(b + HDR, n - HDR))
        return SAGE_ERR_ARGUMENT;
    if (u32(b + 8) != SAGE_SAVE_FORMAT_VERSION)
        return SAGE_ERR_UNSUPPORTED;
    count = u32(b + 12);
    if (count > max_count)
        return SAGE_ERR_LIMIT;
    for (i = 0; i < count; i++) {
        uint64_t size;
        SageGuid id;
        if (off > n || n - off < ROW)
            return SAGE_ERR_ARGUMENT;
        id = guid(b + off);
        size = u64(b + off + 24);
        if (sage_guid_is_null(id) || (i && sage_guid_compare(prev, id) >= 0) ||
            !u32(b + off + 16) || u32(b + off + 20) || u32(b + off + 36) || size > n - off - ROW)
            return SAGE_ERR_ARGUMENT;
        if (u32(b + off + 32) != sage_crc32(b + off + ROW, (size_t)size))
            return SAGE_ERR_ARGUMENT;
        prev = id;
        off += ROW + (size_t)size;
    }
    return off == n ? SAGE_OK : SAGE_ERR_ARGUMENT;
}
static SageResult encode(SageSave *s, uint64_t seq, uint8_t **out, size_t *size) {
    uint8_t **data;
    size_t *sizes;
    size_t total = HDR, off;
    uint32_t i;
    SageResult r = SAGE_OK;
    uint8_t *b = NULL;
    if (!seq)
        return SAGE_ERR_ARGUMENT;
    *out = NULL;
    *size = 0;
    data = (uint8_t **)sage_calloc(&s->a, s->count ? s->count : 1, sizeof(*data));
    sizes = (size_t *)sage_calloc(&s->a, s->count ? s->count : 1, sizeof(*sizes));
    if (!data || !sizes) {
        r = SAGE_ERR_NOMEM;
        goto done;
    }
    for (i = 0; i < s->count; i++) {
        r = s->p[i].capture(s->p[i].user, &s->a, &data[i], &sizes[i]);
        if (r != SAGE_OK)
            goto done;
        if ((sizes[i] && !data[i]) || sizes[i] > s->p[i].max_bytes ||
            ROW > s->cfg.max_bytes - total || sizes[i] > s->cfg.max_bytes - total - ROW) {
            r = SAGE_ERR_LIMIT;
            goto done;
        }
        total += ROW + sizes[i];
    }
    b = (uint8_t *)sage_calloc(&s->a, 1, total);
    if (!b) {
        r = SAGE_ERR_NOMEM;
        goto done;
    }
    memcpy(b, "SAGESAV2", 8);
    w32(b + 8, 2);
    w32(b + 12, s->count);
    w64(b + 16, seq);
    w64(b + 24, total);
    off = HDR;
    for (i = 0; i < s->count; i++) {
        w64(b + off, s->p[i].id.lo);
        w64(b + off + 8, s->p[i].id.hi);
        w32(b + off + 16, s->p[i].version);
        w64(b + off + 24, sizes[i]);
        w32(b + off + 32, sage_crc32(data[i], sizes[i]));
        if (sizes[i])
            memcpy(b + off + ROW, data[i], sizes[i]);
        off += ROW + sizes[i];
    }
    w32(b + 32, sage_crc32(b + HDR, total - HDR));
    w32(b + 36, sage_crc32(b, 36));
    *out = b;
    *size = total;
    b = NULL;
done:
    if (data)
        for (i = 0; i < s->count; i++)
            sage_free(&s->a, data[i]);
    sage_free(&s->a, data);
    sage_free(&s->a, sizes);
    sage_free(&s->a, b);
    return r;
}
SageResult sage_save_encode(SageSave *s, uint64_t seq, uint8_t **out, size_t *size) {
    SageResult r;
    if (!s || !out || !size)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    s->busy = 1;
    r = encode(s, seq, out, size);
    s->busy = 0;
    return r;
}
static SageResult restore(SageSave *s, const uint8_t *b, size_t n) {
    SageResult r;
    void **staged = NULL;
    uint32_t prepared = 0, i, j, rows;
    size_t offsets[256], off = HDR;
    if (n > s->cfg.max_bytes)
        return SAGE_ERR_LIMIT;
    r = valid(b, n, s->cfg.max_participants);
    if (r != SAGE_OK)
        return r;
    rows = u32(b + 12);
    for (i = 0; i < rows; i++) {
        int known = 0;
        offsets[i] = off;
        for (j = 0; j < s->count; j++)
            if (sage_guid_equal(guid(b + off), s->p[j].id)) {
                known = 1;
                break;
            }
        if (!known)
            return SAGE_ERR_UNSUPPORTED;
        off += ROW + (size_t)u64(b + off + 24);
    }
    staged = (void **)sage_calloc(&s->a, s->count ? s->count : 1, sizeof(*staged));
    if (!staged)
        return SAGE_ERR_NOMEM;
    for (i = 0; i < s->count; i++) {
        SageSaveParticipant *p = s->p + i;
        uint32_t version = p->version, steps = 0;
        size_t len = 0;
        const uint8_t *input = NULL;
        uint8_t *owned = NULL;
        int found = 0;
        for (j = 0; j < rows; j++)
            if (sage_guid_equal(guid(b + offsets[j]), p->id)) {
                off = offsets[j];
                found = 1;
                version = u32(b + off + 16);
                len = (size_t)u64(b + off + 24);
                input = b + off + ROW;
                break;
            }
        if ((!found && !(p->flags & SAGE_SAVE_OPTIONAL)) || version > p->version) {
            r = SAGE_ERR_UNSUPPORTED;
            goto done;
        }
        if (len > p->max_bytes) {
            r = SAGE_ERR_LIMIT;
            goto done;
        }
        while (version < p->version) {
            uint8_t *next = NULL;
            size_t next_size = 0;
            if (!p->migrate) {
                r = SAGE_ERR_UNSUPPORTED;
                break;
            }
            if (++steps > 64) {
                r = SAGE_ERR_LIMIT;
                break;
            }
            r = p->migrate(p->user, version, input, len, &s->a, &next, &next_size);
            sage_free(&s->a, owned);
            owned = next;
            input = next;
            len = next_size;
            if (r != SAGE_OK)
                break;
            if ((len && !input) || len > p->max_bytes || len > s->cfg.max_bytes) {
                r = SAGE_ERR_LIMIT;
                break;
            }
            version++;
        }
        if (r == SAGE_OK)
            r = p->prepare(p->user, input, len, &s->a, &staged[i]);
        sage_free(&s->a, owned);
        if (r != SAGE_OK) {
            if (staged[i])
                p->discard(p->user, staged[i]);
            goto done;
        }
        prepared++;
    }
    for (i = 0; i < s->count; i++)
        s->p[i].commit(s->p[i].user, staged[i]);
    prepared = 0;
done:
    for (i = 0; i < prepared; i++)
        s->p[i].discard(s->p[i].user, staged[i]);
    sage_free(&s->a, staged);
    return r;
}
SageResult sage_save_restore(SageSave *s, const uint8_t *b, size_t n) {
    SageResult r;
    if (!s || !b)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    s->busy = 1;
    r = restore(s, b, n);
    s->busy = 0;
    return r;
}
typedef struct Slots {
    uint8_t *b[2];
    size_t n[2];
    int good[2], best;
    uint32_t damaged;
    uint64_t seq;
} Slots;
static void slots_free(SageSave *s, Slots *x) {
    sage_free(&s->a, x->b[0]);
    sage_free(&s->a, x->b[1]);
}
static SageResult slots_read(SageSave *s, const SageSaveStore *io, Slots *x) {
    uint32_t i;
    memset(x, 0, sizeof(*x));
    x->best = -1;
    for (i = 0; i < 2; i++) {
        size_t got = 0;
        SageResult r = io->read(io->user, i, NULL, 0, &x->n[i]);
        if (r == SAGE_ERR_NOT_FOUND)
            continue;
        if (r != SAGE_OK)
            return r;
        if (x->n[i] > s->cfg.max_bytes)
            return SAGE_ERR_LIMIT;
        if (x->n[i] < HDR) {
            x->damaged++;
            continue;
        }
        x->b[i] = (uint8_t *)sage_alloc(&s->a, x->n[i]);
        if (!x->b[i])
            return SAGE_ERR_NOMEM;
        r = io->read(io->user, i, x->b[i], x->n[i], &got);
        if (r != SAGE_OK)
            return r;
        if (got != x->n[i])
            return SAGE_ERR_BUSY;
        r = valid(x->b[i], got, 256);
        if (r == SAGE_ERR_UNSUPPORTED)
            return r;
        if (r != SAGE_OK) {
            x->damaged++;
            continue;
        }
        x->good[i] = 1;
        if (x->best < 0 || u64(x->b[i] + 16) > x->seq) {
            x->best = (int)i;
            x->seq = u64(x->b[i] + 16);
        }
    }
    if (x->good[0] && x->good[1] && u64(x->b[0] + 16) == u64(x->b[1] + 16) &&
        (x->n[0] != x->n[1] || memcmp(x->b[0], x->b[1], x->n[0])))
        return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}
static void recovery(SageSaveRecovery *out, const Slots *x) {
    if (out) {
        out->sequence = x->seq;
        out->slot = x->best < 0 ? UINT32_MAX : (uint32_t)x->best;
        out->damaged_slots = x->damaged;
    }
}
SageResult sage_save_commit(SageSave *s, const SageSaveStore *io, SageSaveRecovery *out) {
    Slots x;
    SageResult r;
    uint8_t *b = NULL;
    size_t n = 0;
    uint32_t slot;
    if (!s || !io || !io->read || !io->write)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    s->busy = 1;
    r = slots_read(s, io, &x);
    if (r != SAGE_OK)
        goto done;
    if (x.seq == UINT64_MAX) {
        r = SAGE_ERR_LIMIT;
        goto done;
    }
    if (x.best >= 0) {
        size_t off = HDR;
        uint32_t i, j;
        const uint8_t *old = x.b[x.best];
        for (i = 0; i < u32(old + 12); i++) {
            int known = 0;
            for (j = 0; j < s->count; j++)
                if (sage_guid_equal(guid(old + off), s->p[j].id)) {
                    known = 1;
                    if (u32(old + off + 16) > s->p[j].version) {
                        r = SAGE_ERR_UNSUPPORTED;
                        goto done;
                    }
                    break;
                }
            if (!known) {
                r = SAGE_ERR_UNSUPPORTED;
                goto done;
            }
            off += ROW + (size_t)u64(old + off + 24);
        }
    }
    slot = x.best < 0 ? 0 : 1u - (uint32_t)x.best;
    r = encode(s, x.seq + 1, &b, &n);
    if (r != SAGE_OK)
        goto done;
    r = io->write(io->user, slot, b, n);
    if (r == SAGE_OK) {
        x.seq++;
        x.best = (int)slot;
    }
    recovery(out, &x);
done:
    slots_free(s, &x);
    sage_free(&s->a, b);
    s->busy = 0;
    return r;
}
SageResult sage_save_recover(SageSave *s, const SageSaveStore *io, SageSaveRecovery *out) {
    Slots x;
    SageResult r;
    if (!s || !io || !io->read)
        return SAGE_ERR_ARGUMENT;
    if (s->busy)
        return SAGE_ERR_BUSY;
    s->busy = 1;
    r = slots_read(s, io, &x);
    if (r == SAGE_OK) {
        recovery(out, &x);
        r = x.best < 0 ? SAGE_ERR_NOT_FOUND : restore(s, x.b[x.best], x.n[x.best]);
    }
    slots_free(s, &x);
    s->busy = 0;
    return r;
}
