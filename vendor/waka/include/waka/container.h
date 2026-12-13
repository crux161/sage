/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_CONTAINER_H
#define WAKA_CONTAINER_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct WakaContainerPolicy {
    uint32_t abi_version, bytecode_min, bytecode_max;
    /* Optional SHA-256 fingerprints of the exact expected chunk payloads. */
    const unsigned char* effects_sha256;
    const unsigned char* dependencies_sha256;
} WakaContainerPolicy;
typedef struct WakaContainerView {
    const unsigned char* code;
    size_t code_size;
} WakaContainerView;
/* Pure, allocation-free validation. Input must remain alive while view is used.
 * 0 success; 1 malformed; 2 incompatible; 3 binding/dependency drift. */
int waka_container_validate(const void*, size_t, const WakaContainerPolicy*, WakaContainerView*);
void waka_sha256(const void*, size_t, unsigned char digest[32]);
#ifdef __cplusplus
}
#endif
#endif
