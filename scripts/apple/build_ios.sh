#!/bin/bash
# The iPhone and iPad app: configures the ios preset, archives it signed for development and exports the IPA to
# "game/out/ios/Enter the Matrix.ipa" (named after the display name). Needs fetch_deps.sh, prepare_game.sh and
# bake_hd_pack.sh to have run. Environment:
#   XBE_WITHOUT_HD_PACK=ON      build without the HD pack
#   XBE_DEVELOPMENT_TEAM=<id>   sign with this Apple developer team (default: the CMake cache value)
#   XBE_BUNDLE_ID=<id>          use this bundle identifier (default: the CMake cache value)
set -euo pipefail
game="$(cd "$(dirname "$0")/../../game" && pwd)"
cd "$game"

args=(-DXBE_WITHOUT_HD_PACK="${XBE_WITHOUT_HD_PACK:-OFF}"
      -DXBE_LAUNCHER_MUSIC="$game/out/deps/win/EnterTheMatrixRemastered/launcher/music.mp3")
[[ -n "${XBE_DEVELOPMENT_TEAM:-}" ]] && args+=(-DXBE_DEVELOPMENT_TEAM="$XBE_DEVELOPMENT_TEAM")
[[ -n "${XBE_BUNDLE_ID:-}" ]] && args+=(-DXBE_BUNDLE_ID="$XBE_BUNDLE_ID")
cmake --preset ios "${args[@]}"

team="$(sed -n 's/^XBE_DEVELOPMENT_TEAM:STRING=//p' out/build/ios/CMakeCache.txt)"
export_options="$game/out/ios/ExportOptions.plist"
mkdir -p "$game/out/ios"
cp apple/ExportOptions.plist "$export_options"
plutil -replace teamID -string "$team" "$export_options"

xcodebuild -project out/build/ios/game.xcodeproj -scheme EnterTheMatrix -configuration Release \
    -destination 'generic/platform=iOS' -allowProvisioningUpdates \
    archive -archivePath out/ios/EnterTheMatrix.xcarchive
xcodebuild -exportArchive -archivePath out/ios/EnterTheMatrix.xcarchive -exportPath out/ios \
    -exportOptionsPlist "$export_options" -allowProvisioningUpdates
echo "$game/out/ios/Enter the Matrix.ipa"
