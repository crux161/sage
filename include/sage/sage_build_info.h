/*
 * SAGE build provenance & NIMBUS SDK identification (pure C99).
 *
 * For build products compiled with the NIMBUS SDK toolchain, embeds the exact
 * SDK build-id, version, target, and manifest SHA-256 directly in the binary
 * (inspectable via `strings` / `readelf` as well as runtime query).
 */
#ifndef SAGE_BUILD_INFO_H
#define SAGE_BUILD_INFO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SageBuildInfo {
    int32_t built_with_nimbus_sdk;
    const char* nimbus_sdk_version;
    const char* nimbus_sdk_build_id;
    const char* nimbus_sdk_target;
    const char* nimbus_sdk_manifest_sha256;
    const char* physics_backend;
    const char* full_stamp;
} SageBuildInfo;

void sage_build_info_get(SageBuildInfo* out_info);

/* Retained printable stamp string (includes NIMBUS SDK build-id on KUMO builds). */
const char* sage_build_id_string(void);

/* Returns the NIMBUS SDK build-id when built with nimbus-sdk, or "" on host builds. */
const char* sage_nimbus_sdk_build_id(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_BUILD_INFO_H */
