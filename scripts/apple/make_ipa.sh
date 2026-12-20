#!/bin/bash
# Makes a signed iPhone/iPad IPA from YOUR OWN disc on this Mac, in one go: fetches the dependencies, translates the
# game from the disc, bakes the HD texture pack and builds, signs and exports the app.
#
# Usage: scripts/apple/make_ipa.sh <Enter the Matrix (USA) (Rev 1).iso> [--team TEAMID] [--bundle-id ID] [--no-hd]
#   --team       Apple developer team that signs the app. Default: the team of the first "Apple Development"
#                certificate in your keychain (Xcode creates it when you add your Apple ID under Settings -> Accounts).
#   --bundle-id  Bundle identifier. Default: com.<team, lower case>.enterthematrix
#   --no-hd      Leave out the HD texture pack (about 2.5 GB smaller, faster to build)
#
# The IPA holds game code translated from your disc: it is for your own devices, not for sharing.
set -euo pipefail

usage() { sed -n '5,9p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }

iso="" team="" bundle="" hd=ON
while [[ $# -gt 0 ]]; do
    case "$1" in
        --team) team="${2:?}"; shift 2 ;;
        --bundle-id) bundle="${2:?}"; shift 2 ;;
        --no-hd) hd=OFF; shift ;;
        -h|--help) usage ;;
        -*) echo "unknown option: $1" >&2; usage ;;
        *) [[ -z "$iso" ]] || usage; iso="$1"; shift ;;
    esac
done
[[ -n "$iso" ]] || usage
[[ -f "$iso" ]] || { echo "No disc image at: $iso" >&2; exit 1; }

root="$(cd "$(dirname "$0")/../.." && pwd)"

# everything the build needs, checked before the long downloads
for tool in xcodebuild cmake ninja python3; do
    command -v "$tool" > /dev/null || { echo "Missing $tool. Install Xcode, then: brew install cmake ninja" >&2; exit 1; }
done
cmake_version="$(cmake --version | sed -n 's/^cmake version \([0-9]*\.[0-9]*\).*/\1/p')"
if [[ "$(printf '%s\n3.28\n' "$cmake_version" | sort -V | head -1)" != 3.28 ]]; then
    echo "CMake $cmake_version is too old; 3.28 or later is needed: brew upgrade cmake" >&2
    exit 1
fi
for font in BarlowSemiCondensed-SemiBold.ttf JetBrainsMono-Regular.ttf; do
    if [[ ! -f "$HOME/Library/Fonts/$font" ]]; then
        echo "Missing font $font: brew install --cask font-barlow-semi-condensed font-jetbrains-mono" >&2
        exit 1
    fi
done

if [[ -z "$team" ]]; then
    team="$(security find-certificate -a -c "Apple Development" -p 2> /dev/null \
        | openssl x509 -noout -subject -nameopt multiline 2> /dev/null \
        | sed -n 's/^ *organizationalUnitName *= *//p' | head -1)"
    if [[ -z "$team" ]]; then
        echo "No Apple Development certificate found. Open Xcode -> Settings -> Accounts, add your Apple ID," >&2
        echo "choose your team and click Manage Certificates -> + -> Apple Development. Or pass --team TEAMID." >&2
        exit 1
    fi
fi
[[ -n "$bundle" ]] || bundle="com.$(tr '[:upper:]' '[:lower:]' <<< "$team").enterthematrix"
echo "Team $team, bundle id $bundle, HD textures $hd"

"$root/scripts/apple/fetch_deps.sh"
"$root/scripts/apple/prepare_game.sh" "$iso"
if [[ "$hd" == ON && ! -f "$root/game/out/hdpack/hd.pack" ]]; then
    "$root/scripts/apple/bake_hd_pack.sh"
fi

XBE_WITHOUT_HD_PACK=$([[ "$hd" == ON ]] && echo OFF || echo ON) \
XBE_DEVELOPMENT_TEAM="$team" XBE_BUNDLE_ID="$bundle" \
    "$root/scripts/apple/build_ios.sh"

ipa="$root/EnterTheMatrix.ipa"
cp "$root/game/out/ios/Enter the Matrix.ipa" "$ipa"
echo
echo "Done: $ipa"
echo "Install it with Xcode (Window -> Devices and Simulators -> +) or AltStore / SideStore; see the README."
