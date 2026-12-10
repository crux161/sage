/* SPDX-License-Identifier: Apache-2.0 */
/* Private cross-TU helpers for the M20.5 volume backends. Not installed. */
#ifndef SAGE_VOLUME_INTERNAL_H
#define SAGE_VOLUME_INTERNAL_H
#include "sage/sage_volume.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Backend-specific player state (e.g. the Vibrant .vbr directory/slots). The
 * pointer stays valid for the player's lifetime. */
void *sage_volume_player_impl(const SageVolumePlayer *player);

#ifdef __cplusplus
}
#endif
#endif
