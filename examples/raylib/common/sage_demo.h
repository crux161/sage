/*
 * SAGE demo harness (examples only): one include for the shared,
 * Raylib-inspired helpers every demo uses.
 *
 *   sage_demo_camera.h  damped ORBITAL / FREE / FIRST_PERSON rig (rcamera)
 *   sage_demo_easing.h  easing curves + damping factor (reasings)
 *   sage_demo_gui.h     raygui widgets rendered through sage_ui
 *   sage_demo_hud.h     standard status strip + eased camera-mode toast
 *   sage_demo_kit.h     demo_kit.sagepack (CC0 Suzanne, Spot) fitted loading
 *
 * The raylib pieces (rcamera.h, raymath.h, reasings.h, raygui.h) are vendored
 * unmodified under vendor/raylib (zlib; Penner easing BSD-3-Clause). rlgl and
 * rcore are deliberately not used: rendering stays on sage_render3d / sage_ui.
 * Nothing here is part of the SAGE SDK or linked into core archives.
 */
#ifndef SAGE_DEMO_H
#define SAGE_DEMO_H

#include "sage_demo_camera.h"
#include "sage_demo_easing.h"
#include "sage_demo_gui.h"
#include "sage_demo_hud.h"
#include "sage_demo_kit.h"

#endif /* SAGE_DEMO_H */
