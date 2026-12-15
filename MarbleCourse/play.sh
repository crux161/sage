#!/bin/sh
# Launch MarbleCourse in the SAGE 3D host (sage_player3d).
# Tool locations are configurable: SAGE_ROOT, SAGE_BUILD, SAGE_PLAYER3D.
# Extra arguments are forwarded to sage_player3d (for example --frames 300).
set -eu
ROOT="$(cd "$(dirname "$0")" && pwd)"
SAGE_ROOT="${SAGE_ROOT:-$(cd "$ROOT/.." && pwd)}"
SAGE_BUILD="${SAGE_BUILD:-$SAGE_ROOT/build}"
PLAYER="${SAGE_PLAYER3D:-$SAGE_BUILD/sage_player3d}"
PACK="$ROOT/Build/marble_course.sagepack"

if [ ! -x "$PLAYER" ]; then
    echo "play.sh: missing 3D host executable: $PLAYER" >&2
    echo "play.sh: build the sage_player3d target and/or set SAGE_BUILD / SAGE_PLAYER3D" >&2
    exit 1
fi
if [ ! -f "$PACK" ]; then
    echo "play.sh: missing pack: $PACK (run build_marble.py first)" >&2
    exit 1
fi

exec "$PLAYER" \
    --pack "$PACK" \
    --scene "scenes/course_01" \
    --app-id "dev.sage.marble_course" \
    --verbose \
    "$@"
