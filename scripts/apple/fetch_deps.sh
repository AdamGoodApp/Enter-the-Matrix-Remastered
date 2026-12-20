#!/bin/bash
# Downloads what the Apple build needs beside the sources (MoltenVK, the HD texture pack, the Windows release's launcher
# files) into game/out/deps, checks each file's SHA-256 and unpacks it. Files already present and correct are kept.
set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
deps="$root/game/out/deps"
mkdir -p "$deps/download"

release="https://github.com/TheRealAfsan/Enter-the-Matrix-Remastered/releases/download/v1.0"
files=(
    "https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-all.tar 562a15a29bc358446a56a4091c5f7e08f604184187c1d34f712148b61ef17276"
    "$release/EnterTheMatrixRemastered-HD-Textures-part1of3.zip 45542adacaed24210934d85226e37c08f01c9cedb9ce3d6807bc642c4944da45"
    "$release/EnterTheMatrixRemastered-HD-Textures-part2of3.zip 966655077ec1c8a96f727daa5cd82a241eae54d185184d3c6c625cb74627bfef"
    "$release/EnterTheMatrixRemastered-HD-Textures-part3of3.zip 016e477dac09ea5a349099fcbd0646d02ac8bf8b43d16e7fa160e6d69b40e89a"
    "$release/EnterTheMatrixRemastered-v1.0-Windows-x64.zip 77447314c8d36f4c1e23e33ceecf2c5fb46008cb9a960d23b09adec2f3c6d23c"
)

for entry in "${files[@]}"; do
    url="${entry% *}"
    sum="${entry##* }"
    name="$(basename "$url")"
    file="$deps/download/$name"
    if [[ -f "$file" ]] && [[ "$(shasum -a 256 "$file" | cut -d' ' -f1)" == "$sum" ]]; then
        echo "have $name"
        continue
    fi
    echo "downloading $name"
    curl -fL --retry 3 -o "$file.part" "$url"
    got="$(shasum -a 256 "$file.part" | cut -d' ' -f1)"
    if [[ "$got" != "$sum" ]]; then
        echo "error: $name has SHA-256 $got, expected $sum" >&2
        rm -f "$file.part"
        exit 1
    fi
    mv "$file.part" "$file"
done

if [[ ! -d "$deps/MoltenVK" ]]; then
    echo "unpacking MoltenVK"
    tar -xf "$deps/download/MoltenVK-all.tar" -C "$deps"
fi

if [[ ! -f "$deps/hdpack/.done" ]]; then
    echo "unpacking the HD texture pack"
    rm -rf "$deps/hdpack"
    mkdir -p "$deps/hdpack"
    for part in 1 2 3; do
        unzip -q -o "$deps/download/EnterTheMatrixRemastered-HD-Textures-part${part}of3.zip" -d "$deps/hdpack"
    done
    touch "$deps/hdpack/.done"
fi

if [[ ! -f "$deps/win/.done" ]]; then
    echo "unpacking the launcher files of the Windows release"
    rm -rf "$deps/win"
    mkdir -p "$deps/win"
    unzip -q -o "$deps/download/EnterTheMatrixRemastered-v1.0-Windows-x64.zip" '*launcher/*' '*THIRD_PARTY.txt' -d "$deps/win"
    touch "$deps/win/.done"
fi

echo "dependencies ready in $deps"
