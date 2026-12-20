#!/bin/bash
# Makes the game's code for the Apple build from your disc image: copies default.xbe out of it, builds the recompiler
# for this Mac and writes the C++ to game/generated/game.
# Usage: prepare_game.sh <Enter the Matrix (USA) (Rev 1).iso>
set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "usage: $0 <disc image .iso>" >&2
    exit 2
fi
root="$(cd "$(dirname "$0")/../.." && pwd)"
iso="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"

mkdir -p "$root/game/assets"
python3 "$root/scripts/apple/extract_xbe.py" "$iso" "$root/game/assets/default.xbe"

cd "$root/game"
cmake --preset tools
cmake --build out/build/tools
out/build/tools/compiler/xbe_recomp config/game.toml --xdk sdk/xdk

for f in generated/game/x86_func_mapping.cpp generated/game/x86_recomp.63.cpp; do
    if [[ ! -f "$f" ]]; then
        echo "error: the recompiler did not write game/$f" >&2
        exit 1
    fi
done
echo "game code ready in game/generated/game"
