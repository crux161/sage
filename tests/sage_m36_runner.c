/* SPDX-License-Identifier: Apache-2.0 */
/* Executes the SAME branching feature from text and graph SAGEWAK1 assets. */
#include "sage/sage_waka.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Effects { unsigned events, logs; int bad; } Effects;
static void on_log(int32_t warn, const char* text, void* user) {
    Effects* e = (Effects*)user;
    e->logs++;
    if (warn || strcmp(text, "stage_ready") != 0) e->bad = 1;
}
static void on_event(const char* text, SageEntity owner, void* user) {
    Effects* e = (Effects*)user;
    e->events++;
    if (owner != SAGE_NULL_ENTITY || strcmp(text, "branch_taken") != 0) e->bad = 1;
}
int main(int argc, char** argv) {
    FILE* file;
    long len;
    unsigned char* bytes;
    SageWorld* world;
    SageWakaWorld* waka;
    SageWakaConfig config = sage_waka_config_default();
    SageWakaCallbacks callbacks;
    Effects effects = {0, 0, 0};
    char error[256] = {0};
    int i, ok = 1;
    if (argc != 2 || !(file = fopen(argv[1], "rb"))) return 2;
    if (fseek(file, 0, SEEK_END) != 0 || (len = ftell(file)) <= 0 || len > 16 * 1024 * 1024) {
        fclose(file); return 2;
    }
    rewind(file);
    bytes = (unsigned char*)malloc((size_t)len);
    if (!bytes || fread(bytes, 1, (size_t)len, file) != (size_t)len) {
        free(bytes); fclose(file); return 2;
    }
    fclose(file);
    config.register_fixed_system = 0;
    world = sage_ecs_world_create(NULL);
    waka = sage_waka_create(world, &config);
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.on_log = on_log; callbacks.on_event = on_event; callbacks.user_data = &effects;
    sage_waka_set_callbacks(waka, &callbacks);
    if (!world || !waka || sage_waka_load_container(waka, "branching", bytes, (size_t)len,
            error, sizeof(error)) != SAGE_OK || !sage_waka_spawn(waka, SAGE_NULL_ENTITY,
            "branching", "run", error, sizeof(error))) ok = 0;
    for (i = 0; ok && i < 8; ++i) {
        if (sage_waka_step(waka, error, sizeof(error)) != SAGE_OK) ok = 0;
        if (i < 3 && (effects.logs || effects.events)) ok = 0; /* wait actually suspended */
    }
    if (effects.logs != 1 || effects.events != 1 || effects.bad) ok = 0;
    if (!ok) fprintf(stderr, "M36 parity failed: %s (logs=%u events=%u bad=%d)\n",
                     error, effects.logs, effects.events, effects.bad);
    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bytes);
    return ok ? 0 : 1;
}
