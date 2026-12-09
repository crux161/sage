/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Persistent 128-bit identity (SageGuid) for authoring-time references that
 * must survive entity deletion/recreation, scene reloads, and asset renames.
 * Runtime handles (SageEntity, SageAssetHandle) stay runtime-scoped; GUIDs are
 * the durable cross-reference layer.
 *
 * Pure C99 POD: zero OS / SDL / C++ runtime dependencies (relibc / KUMO safe).
 * Random GUIDs come from an explicitly seeded splitmix64 stream so hosts stay
 * deterministic and capability-safe (no ambient entropy); seed it from your
 * platform clock or entropy grant. Deterministic name+seed GUIDs use XXH64.
 */
#ifndef SAGE_GUID_H
#define SAGE_GUID_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SageGuid {
    uint64_t lo;
    uint64_t hi;
} SageGuid;

static inline SageGuid sage_guid_null(void) {
    SageGuid guid;
    guid.lo = 0u;
    guid.hi = 0u;
    return guid;
}

#define SAGE_GUID_NULL sage_guid_null()

static inline int sage_guid_is_null(SageGuid guid) {
    return guid.lo == 0u && guid.hi == 0u;
}

static inline int sage_guid_equal(SageGuid a, SageGuid b) {
    return a.lo == b.lo && a.hi == b.hi;
}

/* Canonical ordering: hi word first (UUID byte order), then lo. -1 / 0 / +1. */
int sage_guid_compare(SageGuid a, SageGuid b);

/* 64-bit hash suitable for hash tables (never 0 for non-null GUIDs). */
uint64_t sage_guid_hash(SageGuid guid);

/* Explicitly seeded splitmix64 stream; the same seed replays the same GUIDs. */
typedef struct SageGuidRng {
    uint64_t state;
} SageGuidRng;

void sage_guid_rng_seed(SageGuidRng* rng, uint64_t seed);
SageGuid sage_guid_random(SageGuidRng* rng);

/*
 * Deterministic GUID from a name and seed: lo = XXH64(name, seed),
 * hi = XXH64(name, seed + 0x5A6E67756964). NULL/empty names hash the empty
 * string. Stable across processes, builds, and file moves.
 */
SageGuid sage_guid_from_name(const char* name, uint64_t seed);

/* Canonical lowercase UUID text: 8-4-4-4-12 hex digits, 36 chars + NUL. */
#define SAGE_GUID_STRING_CAPACITY 37u

/*
 * Parses canonical hyphenated UUID text (case-insensitive hex). Returns 1 on
 * success, 0 on malformed input; *out_guid is untouched on failure.
 */
int sage_guid_parse(const char* text, SageGuid* out_guid);

/* Writes 36 lowercase UUID chars + NUL into out_text (>= 37 bytes). */
void sage_guid_format(SageGuid guid, char* out_text);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_GUID_H */
