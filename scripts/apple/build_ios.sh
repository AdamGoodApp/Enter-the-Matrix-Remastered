#!/bin/bash
# The iPhone and iPad app: configures the ios preset, archives it signed for development and exports the IPA to
# "game/out/ios/Enter the Matrix.ipa" (named after the display name). Needs fetch_deps.sh, prepare_game.sh and
# bake_hd_pack.sh to have run; XBE_WITHOUT_HD_PACK=ON scripts/apple/build_ios.sh builds without the HD pack.
set -euo pipefail
game="$(cd "$(dirname "$0")/../../game" && pwd)"
cd "$game"
cmake --preset ios -DXBE_WITHOUT_HD_PACK="${XBE_WITHOUT_HD_PACK:-OFF}" \
    -DXBE_LAUNCHER_MUSIC="$game/out/deps/win/EnterTheMatrixRemastered/launcher/music.mp3"
xcodebuild -project out/build/ios/game.xcodeproj -scheme EnterTheMatrix -configuration Release \
    -destination 'generic/platform=iOS' -allowProvisioningUpdates \
    archive -archivePath out/ios/EnterTheMatrix.xcarchive
xcodebuild -exportArchive -archivePath out/ios/EnterTheMatrix.xcarchive -exportPath out/ios \
    -exportOptionsPlist apple/ExportOptions.plist -allowProvisioningUpdates
echo "$game/out/ios/Enter the Matrix.ipa"
