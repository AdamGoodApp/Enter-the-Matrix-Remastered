#!/usr/bin/env bash
# Bakes the unpacked HD texture pack (game/out/deps/hdpack, made by fetch_deps.sh) into game/out/hdpack/hd.pack.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GAME="$ROOT/game"
TOOL="$GAME/out/build/tools/compiler/hdpack_bake"
SRC="$GAME/sdk/tools/hdpack/main.cpp"
IN="$GAME/out/deps/hdpack/textures/replacement"
OUT="$GAME/out/hdpack"

if [[ ! -d "$IN" ]]; then
    echo "bake_hd_pack: $IN is missing: run scripts/apple/fetch_deps.sh" >&2
    exit 1
fi

if [[ ! -x "$TOOL" || "$SRC" -nt "$TOOL" ]]; then
    (cd "$GAME" && cmake --preset tools && cmake --build out/build/tools --target hdpack_bake)
fi

mkdir -p "$OUT"
"$TOOL" "$IN" "$IN/aliases.txt" "$OUT/hd.pack"
cp "$IN/aliases.txt" "$OUT/aliases.txt"
