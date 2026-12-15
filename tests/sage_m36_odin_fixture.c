/* SPDX-License-Identifier: Apache-2.0 */
/* Native owner setup only. The Odin test calls the generated foreign bindings. */
#include "sage/sage_waka.h"
#include "sage_waka_bindings.h"
#include <stddef.h>

void* sage_m36_odin_create(void) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SageWakaConfig config = sage_waka_config_default();
    SageWakaWorld* waka;
    SageGuid guid = {UINT64_C(0xfedcba9876543210), UINT64_C(0x123456789abcdef0)};
    SageTransform transform = {{1,2,3}, {0,0,0,1}, {1,1,1}};
    SageEntity entity;
    if (!world) return NULL;
    entity = sage_ecs_entity_create_with_guid(world, guid);
    if (!entity || sage_ecs_transform_set(world, entity, &transform) != SAGE_OK) {
        sage_ecs_world_destroy(world); return NULL;
    }
    config.register_fixed_system = 0;
    waka = sage_waka_create(world, &config);
    if (!waka) sage_ecs_world_destroy(world);
    return waka;
}
void sage_m36_odin_destroy(void* host) {
    SageWorld* world = sage_waka_world((SageWakaWorld*)host);
    sage_waka_destroy((SageWakaWorld*)host);
    sage_ecs_world_destroy(world);
}
uint32_t sage_m36_odin_entity(void* host) {
    SageEntity entity = 0;
    (void)sage_ecs_entity_snapshot(sage_waka_world((SageWakaWorld*)host), &entity, 1);
    return entity;
}
size_t sage_m36_odin_layout(uint32_t index) {
    const size_t layout[] = {sizeof(SageWakaTransform), offsetof(SageWakaTransform, rotation),
        offsetof(SageWakaTransform, scale), sizeof(SageWakaRayHit), offsetof(SageWakaRayHit, fraction),
        offsetof(SageWakaRayHit, material_tag), sizeof(WakaGuid), sizeof(WakaEntity), sizeof(WakaBindStatus)};
    return index < sizeof(layout)/sizeof(layout[0]) ? layout[index] : 0;
}
