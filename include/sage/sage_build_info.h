/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE build provenance, SDK versioning & NIMBUS SDK identification (pure C99).
 *
 * Exposes engine semver, SDK ABI version, target triple, git revision, and —
 * for build products compiled with the NIMBUS SDK toolchain — embeds the exact
 * SDK build-id, version, target, and manifest SHA-256 directly in the binary
 * (inspectable via `strings` / `readelf` as well as runtime query).
 */
#ifndef SAGE_BUILD_INFO_H
#define SAGE_BUILD_INFO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SAGE_VERSION_MAJOR
#define SAGE_VERSION_MAJOR 0u
#endif
#ifndef SAGE_VERSION_MINOR
#define SAGE_VERSION_MINOR 14u
#endif
#ifndef SAGE_VERSION_PATCH
#define SAGE_VERSION_PATCH 0u
#endif
#ifndef SAGE_VERSION_STRING
#define SAGE_VERSION_STRING "0.14.0"
#endif

/* Monotonic binary/C-ABI contract version for external SDK packs & dynamic loaders. */
#ifndef SAGE_SDK_ABI_VERSION
#define SAGE_SDK_ABI_VERSION 1u
#endif

#define SAGE_MAKE_VERSION(major, minor, patch) \
    ((((uint32_t)(major) & 0x3FFu) << 22) |    \
     (((uint32_t)(minor) & 0x3FFu) << 12) |    \
     ((uint32_t)(patch) & 0xFFFu))

typedef struct SageBuildInfo {
    int32_t built_with_nimbus_sdk;
    const char* nimbus_sdk_version;
    const char* nimbus_sdk_build_id;
    const char* nimbus_sdk_target;
    const char* nimbus_sdk_manifest_sha256;
    const char* physics_backend;
    const char* full_stamp;
    uint32_t version_major;
    uint32_t version_minor;
    uint32_t version_patch;
    uint32_t sdk_abi_version;
    const char* version_string;
    const char* git_sha;
    const char* target_triple;
} SageBuildInfo;

void sage_build_info_get(SageBuildInfo* out_info);

/* Engine semver and SDK ABI runtime getters (useful over dlopen() / dynamic SDK loading). */
const char* sage_version_string(void);
uint32_t sage_version_packed(void);
uint32_t sage_sdk_abi_version(void);
const char* sage_git_sha_string(void);
const char* sage_target_triple_string(void);

/* Retained printable stamp string (includes NIMBUS SDK build-id on KUMO builds). */
const char* sage_build_id_string(void);

/* Returns the NIMBUS SDK build-id when built with nimbus-sdk, or "" on host builds. */
const char* sage_nimbus_sdk_build_id(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_BUILD_INFO_H */
