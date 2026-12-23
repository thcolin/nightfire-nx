#!/usr/bin/env bash
# Build 007: Nightfire as two Switch homebrew NROs and stage an SD layout:
#
#   <SD>/switch/nightfire/nightfire.nro          default.xbe
#   <SD>/switch/nightfire/nightfire_driving.nro  Driving.xbe (started by the
#                                                first for a driving mission)
#   <SD>/switch/nightfire/nightfire_env.txt      KEY=VALUE settings
#   <SD>/switch/nightfire/LICENSES.txt           licences of what is linked in
#   <SD>/switch/nightfire/game/                  the extracted disc
#   <SD>/switch/nightfire/nightfire_log.txt      written at run time
#
# Needs devkitA64, libnx, switch-sdl2 and switch-mesa (libEGL, libglapi,
# libdrm_nouveau). On macOS, through the local devkitpro-mesa-rust image:
#
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $PWD:$PWD -w $PWD \
#       devkitpro-mesa-rust bash switch/build.sh
#
# Environment:
#   DEVKITPRO    default /opt/devkitpro
#   BUILD_DIR    default build-switch
#   JOBS         parallel compile jobs (default 6: a lifted chunk takes
#                about 1.5 GB in GCC)
#   SD_ROOT      staging SD root (default switch_sd, gitignored)
#   STAGE_GAME=1 also copy game/ (the extracted disc, ~1.5 GB) to the SD
#   NF_SWITCH_ICON  256x256 JPEG for the homebrew menu (libnx's otherwise)
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
BUILD="${BUILD_DIR:-$REPO/build-switch}"
SD="${SD_ROOT:-$REPO/switch_sd}"
JOBS="${JOBS:-6}"

fail() { echo "error: $*" >&2; exit 1; }
[ -f "$DEVKITPRO/cmake/Switch.cmake" ] || fail "devkitPro not found at $DEVKITPRO"
[ -f "$DEVKITPRO/portlibs/switch/include/SDL2/SDL.h" ] || fail "switch-sdl2 missing"
[ -f "$DEVKITPRO/portlibs/switch/lib/libEGL.a" ] || fail "switch-mesa missing"
for t in main driving; do
    [ -f "$REPO/gen/$t/recomp_funcs.h" ] || fail "no gen/$t (tools/lift.sh $t)"
done

cmake -S "$REPO" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DNF_SWITCH_ICON="${NF_SWITCH_ICON:-}" >/dev/null
ninja -C "$BUILD" -j"$JOBS" nightfire_nro nightfire_driving_nro

DEST="$SD/switch/nightfire"
mkdir -p "$DEST"
cp "$BUILD/nightfire.nro" "$BUILD/nightfire_driving.nro" "$DEST/"
# What the NROs are built from; SDL's licence is the head of its own header.
{
    echo "Linked from devkitPro: SDL2 (zlib, below), Mesa 20.1 and libdrm_nouveau"
    echo "(MIT, https://docs.mesa3d.org/license.html), libnx (ISC,"
    echo "https://github.com/switchbrew/libnx/blob/master/LICENSE.md), newlib and the"
    echo "GCC runtime (https://sourceware.org/newlib/COPYING.NEWLIB, GPL-3.0 with the"
    echo "runtime library exception)."
    for f in LICENSE.nightfire-recomp xboxrecomp/LICENSE xboxrecomp/NOTICE \
             xboxrecomp/LICENSES/LGPL-2.1.txt; do
        printf '\n======== %s\n\n' "$f"
        cat "$REPO/$f"
    done
    printf '\n======== SDL2\n\n'
    sed '/\*\//q' "$DEVKITPRO/portlibs/switch/include/SDL2/SDL.h"
} > "$DEST/LICENSES.txt"
# The settings template, unless the card already has one (it may hold edits).
[ -e "$DEST/nightfire_env.txt" ] || cp "$REPO/switch/nightfire_env.txt" "$DEST/"
if [ "${STAGE_GAME:-0}" = "1" ]; then
    [ -f "$REPO/game/default.xbe" ] || fail "no extracted disc in game/"
    mkdir -p "$DEST/game"
    rsync -a --size-only "$REPO/game/" "$DEST/game/"
fi
echo "staged $DEST"
for n in nightfire nightfire_driving; do
    echo "  $n.nro $(wc -c < "$DEST/$n.nro" | tr -d ' ') bytes"
done
echo "  copy $DEST to the card (game/ too: STAGE_GAME=1 or by hand) and start"
echo "  nightfire.nro from hbmenu through a game (hold R) for full memory."
