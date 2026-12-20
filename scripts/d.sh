#!/bin/sh
# d.sh <name|hexaddr> [n]  disassemble a config symbol or address
cd "$(dirname "$0")/.."
a=$(grep -E "^$1 +=" research/xbe_scan/merged.toml | head -1 | sed -E 's/.*= 0x([0-9A-F]+).*/\1/')
[ -z "$a" ] && a=$1
echo "=== $1 $a"
python scripts/xbe_dis.py game/assets/default.xbe $a ${2:-70} --stop-ret
