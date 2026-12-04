#!/usr/bin/env bash
# Lift one of the disc's executables into gen/<target> with the vendored
# toolkit (the five stages of stefredcore's scripts/recompile.ps1).
#
#   tools/lift.sh main|driving [game_dir]
#
# PYTHON: an interpreter with capstone (default: .venv/bin/python).
# Stage outputs go to build-lift/<target>/, the C to gen/<target>/.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
T=${1:?main or driving}
GAME="$(cd "${2:-$REPO/game}" && pwd)"
case $T in
    main)    XBE=$GAME/default.xbe ;;
    driving) XBE=$GAME/Driving.xbe ;;
    *) echo "main or driving" >&2; exit 1 ;;
esac
PY=${PYTHON:-$REPO/.venv/bin/python}
SEEDS=$REPO/config/seeds/$T.json
MAN=$REPO/src/manual_$T.c
W=$REPO/build-lift/$T
GEN=$REPO/gen/$T
mkdir -p "$W/disasm" "$W/func_id" "$W/abi"
cd "$REPO/xboxrecomp"
step() { echo "  $T: $1"; }
step parse;   "$PY" -m tools.xbe_parser "$XBE" --json "$W/analysis.json" > "$W/parse.log" 2>&1
step disasm;  "$PY" -m tools.disasm "$XBE" -o "$W/disasm" --seed-functions "$SEEDS" --analysis-json "$W/analysis.json" > "$W/disasm.log" 2>&1
step func_id; "$PY" -m tools.func_id "$XBE" --functions "$W/disasm/functions.json" --strings "$W/disasm/strings.json" --xrefs "$W/disasm/xrefs.json" -o "$W/func_id" > "$W/func_id.log" 2>&1
step abi;     "$PY" -m tools.abi_analysis "$XBE" --disasm-dir "$W/disasm" --func-id-dir "$W/func_id" --output-dir "$W/abi" > "$W/abi.log" 2>&1
step lift
rm -rf "$W/gen_new"
"$PY" -m tools.recomp "$XBE" --all --split 250 --gen-dir "$W/gen_new" -o "$W/recomp" \
    --disasm-dir "$W/disasm" --func-id-dir "$W/func_id" --abi-dir "$W/abi" \
    --exclude-manual "$MAN" > "$W/lift.log" 2>&1
# Only changed files into gen/, so a build recompiles just those.
mkdir -p "$GEN"
rsync -a --checksum --delete "$W/gen_new/" "$GEN/"
echo "  $T: $(ls "$GEN" | wc -l | tr -d ' ') files in gen/$T"
