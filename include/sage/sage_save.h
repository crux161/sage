/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_SAVE_H
#define SAGE_SAVE_H
#include "sage_guid.h"
#include "sage_platform.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_SAVE_FORMAT_VERSION 2u
typedef struct SageSave SageSave;
enum { SAGE_SAVE_OPTIONAL = 1u }; /* missing old section prepares NULL/0 defaults */
/* All returned buffers use the supplied allocator. migrate performs exactly
 * from_version -> from_version+1. prepare validates current-version bytes and
 * allocates a replacement without changing live state. All prepare calls must
 * succeed before infallible commit callbacks take ownership. discard aborts. */
typedef struct SageSaveParticipant {
    SageGuid id;
    uint32_t version;
    uint32_t flags;
    size_t max_bytes;
    void *user;
    SageResult (*capture)(void *, const SageAllocator *, uint8_t **, size_t *);
    SageResult (*migrate)(void *, uint32_t, const uint8_t *, size_t, const SageAllocator *,
                          uint8_t **, size_t *);
    SageResult (*prepare)(void *, const uint8_t *, size_t, const SageAllocator *, void **);
    void (*commit)(void *, void *);
    void (*discard)(void *, void *);
} SageSaveParticipant;
typedef struct SageSaveConfig {
    uint32_t max_participants;
    size_t max_bytes;
} SageSaveConfig;
/* Two slots, one writer. read(NULL,0) queries size; write must publish a complete
 * durable file atomically. Quota/checksums protect reads. An interrupted inactive
 * slot never replaces the last valid save. No callbacks/paths are deserialized. */
typedef struct SageSaveStore {
    void *user;
    SageResult (*read)(void *, uint32_t slot, uint8_t *, size_t capacity, size_t *size);
    SageResult (*write)(void *, uint32_t slot, const uint8_t *, size_t size);
} SageSaveStore;
typedef struct SageSaveRecovery {
    uint64_t sequence;
    uint32_t slot, damaged_slots;
} SageSaveRecovery;
SageSaveConfig sage_save_config_default(void);
SageSave *sage_save_create(const SageSaveConfig *, const SageAllocator *);
SageResult sage_save_destroy(SageSave *);
SageResult sage_save_register(SageSave *, const SageSaveParticipant *);
SageResult sage_save_unregister(SageSave *, SageGuid);
SageResult sage_save_encode(SageSave *, uint64_t sequence, uint8_t **, size_t *);
SageResult sage_save_restore(SageSave *, const uint8_t *, size_t);
SageResult sage_save_commit(SageSave *, const SageSaveStore *, SageSaveRecovery *);
SageResult sage_save_recover(SageSave *, const SageSaveStore *, SageSaveRecovery *);
/* Host-only filesystem adapter, linked separately as sage_save_file. root must
 * already exist and be trusted. a/b plus same-directory temporary files; atomic
 * replace + file/directory fsync on POSIX. Windows uses Replace/Move + flush. */
typedef struct SageSaveFile SageSaveFile;
SageSaveFile *sage_save_file_open(const char *root, const SageAllocator *);
SageSaveStore sage_save_file_store(SageSaveFile *);
void sage_save_file_close(SageSaveFile *);
#ifdef __cplusplus
}
#endif
#endif
