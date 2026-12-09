/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Persistent 128-bit identity (SageGuid). Pure ISO C99, zero OS / SDL / fopen
 * dependencies (relibc / KUMO safe). XXH64 is inlined so the core sage_ecs
 * archive carries no duplicate hash symbols alongside libsage_asset.
 */
#include "sage/sage_guid.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <stddef.h>
#include <string.h>

#define GUID_NAME_SEED_OFFSET 0x5A6E67756964ull /* "Znguid" */

int sage_guid_compare(SageGuid a, SageGuid b) {
    if (a.hi != b.hi) return (a.hi < b.hi) ? -1 : 1;
    if (a.lo != b.lo) return (a.lo < b.lo) ? -1 : 1;
    return 0;
}

uint64_t sage_guid_hash(SageGuid guid) {
    uint64_t h;
    if (sage_guid_is_null(guid)) return 0u;
    h = guid.lo ^ (guid.hi * 0x9E3779B97F4A7C15ull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    return h ? h : 1u;
}

static uint64_t guid_splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void sage_guid_rng_seed(SageGuidRng* rng, uint64_t seed) {
    if (!rng) return;
    rng->state = seed;
}

SageGuid sage_guid_random(SageGuidRng* rng) {
    SageGuid guid;
    if (!rng) return sage_guid_null();
    guid.lo = guid_splitmix64(&rng->state);
    guid.hi = guid_splitmix64(&rng->state);
    if (sage_guid_is_null(guid)) guid.lo = 1u;
    return guid;
}

SageGuid sage_guid_from_name(const char* name, uint64_t seed) {
    SageGuid guid;
    const char* text = name ? name : "";
    size_t len = strlen(text);
    guid.lo = (uint64_t)XXH64(text, len, (XXH64_hash_t)seed);
    guid.hi = (uint64_t)XXH64(text, len, (XXH64_hash_t)(seed + GUID_NAME_SEED_OFFSET));
    if (sage_guid_is_null(guid)) guid.lo = 1u;
    return guid;
}

static int guid_hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int sage_guid_parse(const char* text, SageGuid* out_guid) {
    uint8_t bytes[16];
    uint32_t i;
    uint32_t hex_index = 0u;

    if (!text || !out_guid) return 0;
    if (strlen(text) != 36u) return 0;
    memset(bytes, 0, sizeof(bytes));
    for (i = 0u; i < 36u; ++i) {
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (text[i] != '-') return 0;
        } else {
            int v = guid_hex_value(text[i]);
            if (v < 0) return 0;
            if ((hex_index & 1u) == 0u)
                bytes[hex_index >> 1] = (uint8_t)v;
            else
                bytes[hex_index >> 1] = (uint8_t)((bytes[hex_index >> 1] << 4) | (unsigned)v);
            hex_index++;
        }
    }
    out_guid->hi = 0u;
    out_guid->lo = 0u;
    for (i = 0u; i < 8u; ++i) {
        out_guid->hi = (out_guid->hi << 8) | bytes[i];
        out_guid->lo = (out_guid->lo << 8) | bytes[8u + i];
    }
    return 1;
}

void sage_guid_format(SageGuid guid, char* out_text) {
    static const char hex[] = "0123456789abcdef";
    uint8_t bytes[16];
    uint32_t i;
    uint32_t o = 0u;

    if (!out_text) return;
    for (i = 0u; i < 8u; ++i) {
        bytes[i] = (uint8_t)(guid.hi >> (56u - 8u * i));
        bytes[8u + i] = (uint8_t)(guid.lo >> (56u - 8u * i));
    }
    for (i = 0u; i < 16u; ++i) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) out_text[o++] = '-';
        out_text[o++] = hex[bytes[i] >> 4];
        out_text[o++] = hex[bytes[i] & 0x0Fu];
    }
    out_text[o] = '\0';
}
