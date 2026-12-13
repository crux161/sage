# Raylib-harness demos

Demos built on the shared, Raylib-inspired demo harness (see the
"Shared demo harness & raylib-derived helpers" section of `docs/ROADMAP.md`).

| Path | What it is |
|---|---|
| `common/` | The harness (`sage_demo_harness` library): `sage_demo.h` umbrella, damped camera rig over `rcamera.h`, easing over `reasings.h`, raygui drawn through `sage_ui`, HUD strip, demo-kit loader |
| `material_demo.cpp` | `sage_material_demo`: M17 material & BSSRDF lab (demo-kit Suzanne, raygui live-material sliders) |
| `fluid_demo.cpp` | `sage_fluid_demo`: M20 three-tier fluids; L switches tier 1's liquid between M20 Vulkan PBF and M28 FLIP / PIC (`--liquid=pbf\|flip\|pic`) |
| `explosion_demo.cpp` | `sage_explosion_demo`: Vibrant ground explosion |
| `mesh_phys_demo.cpp` | `sage_mesh_phys_demo`: M19 render-mesh collision |
| `sky_demo.cpp` | `sage_sky_demo`: M5 volumetric sky & weather |

The raylib headers themselves are vendored unmodified in `vendor/raylib/`
(zlib; BSD-3-Clause for the Penner easing equations). `rlgl` and `rcore` are
not used: rendering stays on `sage_render3d` and `sage_ui`. Nothing here is
part of the SAGE SDK.

Shared controls: drag or WASD/arrows orbit (where a demo's keys allow), Q/E or
wheel zoom, C cycles ORBITAL / FREE / FIRST-PERSON, F1 toggles the HUD.

Demos elsewhere in `examples/` keep their own cameras (chase, fly-through,
gameplay, or no 3D camera); a demo moves here when it adopts the harness.
