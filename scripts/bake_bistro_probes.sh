#!/bin/sh
# M24: bake a SAGEPRB1 Bistro interior probe brick for
#   sage_bistro_demo --interior --probe-pack=<out.sagepack> [--hour=H]
#
# usage: scripts/bake_bistro_probes.sh <sage_pack> <bistro_interior.sagebistro> <out.sagepack>
#                                     [grid nx,ny,nz] [face] [spp]
set -eu
SAGE_PACK=${1:?usage: bake_bistro_probes.sh <sage_pack> <interior.sagebistro> <out.sagepack> [grid] [face] [spp]}
SCENE=${2:?missing SAGEBST1 interior scene}
OUT=${3:?missing output SAGEPAK2 path}
GRID=${4:-5,2,5}
FACE=${5:-6}
SPP=${6:-8}
SPEC=$(mktemp "${TMPDIR:-/tmp}/bistro_probes.XXXXXX.ini")
trap 'rm -f "$SPEC"' EXIT INT TERM
cat > "$SPEC" << SPEC_EOF
# Bistro interior probe brick (central cafe / boulevard area).
scene = ${SCENE}
bounds_min = -4.0,0.30,-4.0
bounds_max = 4.0,4.20,4.0
grid = ${GRID}
face = ${FACE}
spp = ${SPP}
bounces = 3
depth_rays = 4
sun_dir = 0.30,0.85,0.35
sun_color = 2.2,2.05,1.75
sun_intensity = 1.0
sky_zenith = 0.28,0.48,0.90
sky_horizon = 0.70,0.78,0.90
clearance = 0.15
SPEC_EOF
"$SAGE_PACK" --output "$OUT" --probe probes/bistro_interior "$SPEC"
