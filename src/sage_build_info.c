/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_build_info.h"

#include <stddef.h>

#ifndef SAGE_BUILT_WITH_NIMBUS_SDK
#define SAGE_BUILT_WITH_NIMBUS_SDK 0
#endif

#ifndef SAGE_NIMBUS_SDK_VERSION
#define SAGE_NIMBUS_SDK_VERSION ""
#endif

#ifndef SAGE_NIMBUS_SDK_BUILD_ID
#define SAGE_NIMBUS_SDK_BUILD_ID ""
#endif

#ifndef SAGE_NIMBUS_SDK_TARGET
#define SAGE_NIMBUS_SDK_TARGET ""
#endif

#ifndef SAGE_NIMBUS_SDK_MANIFEST_SHA256
#define SAGE_NIMBUS_SDK_MANIFEST_SHA256 ""
#endif

#ifndef SAGE_PHYSICS_BACKEND_NAME
#define SAGE_PHYSICS_BACKEND_NAME "jolt"
#endif

#ifndef SAGE_GIT_SHA
#define SAGE_GIT_SHA "unknown"
#endif

#ifndef SAGE_TARGET_TRIPLE
#define SAGE_TARGET_TRIPLE "unknown"
#endif

#if defined(__GNUC__) || defined(__clang__)
#define SAGE_BUILD_KEEP __attribute__((used))
#else
#define SAGE_BUILD_KEEP
#endif

#if SAGE_BUILT_WITH_NIMBUS_SDK
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
SAGE_BUILD_KEEP __attribute__((section(".comment.sage.nimbus_sdk")))
#else
SAGE_BUILD_KEEP
#endif
static const char kSageBuildStamp[] =
    "SAGE_NIMBUS_SDK: version=" SAGE_VERSION_STRING
    " build_id=" SAGE_NIMBUS_SDK_BUILD_ID
    " sdk_version=" SAGE_NIMBUS_SDK_VERSION
    " target=" SAGE_NIMBUS_SDK_TARGET
    " manifest_sha256=" SAGE_NIMBUS_SDK_MANIFEST_SHA256
    " phys=" SAGE_PHYSICS_BACKEND_NAME;
#else
SAGE_BUILD_KEEP
static const char kSageBuildStamp[] =
    "SAGE_HOST_BUILD: version=" SAGE_VERSION_STRING
    " target=" SAGE_TARGET_TRIPLE
    " git=" SAGE_GIT_SHA
    " phys=" SAGE_PHYSICS_BACKEND_NAME;
#endif

void sage_build_info_get(SageBuildInfo* out_info) {
    if (!out_info) return;
    out_info->built_with_nimbus_sdk = SAGE_BUILT_WITH_NIMBUS_SDK;
    out_info->nimbus_sdk_version = SAGE_NIMBUS_SDK_VERSION;
    out_info->nimbus_sdk_build_id = SAGE_NIMBUS_SDK_BUILD_ID;
    out_info->nimbus_sdk_target = SAGE_NIMBUS_SDK_TARGET;
    out_info->nimbus_sdk_manifest_sha256 = SAGE_NIMBUS_SDK_MANIFEST_SHA256;
    out_info->physics_backend = SAGE_PHYSICS_BACKEND_NAME;
    out_info->full_stamp = kSageBuildStamp;
    out_info->version_major = (uint32_t)SAGE_VERSION_MAJOR;
    out_info->version_minor = (uint32_t)SAGE_VERSION_MINOR;
    out_info->version_patch = (uint32_t)SAGE_VERSION_PATCH;
    out_info->sdk_abi_version = (uint32_t)SAGE_SDK_ABI_VERSION;
    out_info->version_string = SAGE_VERSION_STRING;
    out_info->git_sha = SAGE_GIT_SHA;
    out_info->target_triple = SAGE_TARGET_TRIPLE;
}

const char* sage_version_string(void) {
    return SAGE_VERSION_STRING;
}

uint32_t sage_version_packed(void) {
    return SAGE_MAKE_VERSION(SAGE_VERSION_MAJOR, SAGE_VERSION_MINOR, SAGE_VERSION_PATCH);
}

uint32_t sage_sdk_abi_version(void) {
    return (uint32_t)SAGE_SDK_ABI_VERSION;
}

const char* sage_git_sha_string(void) {
    return SAGE_GIT_SHA;
}

const char* sage_target_triple_string(void) {
    return SAGE_TARGET_TRIPLE;
}

const char* sage_build_id_string(void) {
    return kSageBuildStamp;
}

const char* sage_nimbus_sdk_build_id(void) {
    return SAGE_NIMBUS_SDK_BUILD_ID;
}
