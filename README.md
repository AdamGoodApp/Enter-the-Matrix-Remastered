# Enter the Matrix Remastered for iPhone, iPad and Mac

A native arm64 build of the Enter the Matrix Remastered static recompilation for **iOS, iPadOS and macOS**. The Xbox game's code is translated into C++ from your own disc and compiled for Apple chips. It is not an emulator.

> [!IMPORTANT]
> **No original game files are in this repository.** You must supply your own copy of the game: **Enter the Matrix for the original Xbox, USA, Rev 1**. Other regions, revisions and platforms (PS2, GameCube, PC) will not work. Nothing here helps you obtain the game.

## Features

- Native Metal rendering through MoltenVK (Vulkan), with HLSL shaders compiled on the device
- **On-screen touch controller** mapped to the Xbox pad; it hides automatically when a controller is connected
- **Bluetooth controllers** (Xbox, DualSense, MFi) work, including the DualSense adaptive trigger
- **Foldable layout**: on a phone held upright, or a foldable open in portrait, the game sits on the top half and the controller on the bottom, with nothing overlapping. Landscape puts the controls over the full-screen picture
- The full launcher with every setting: Original / Remastered / Ultra presets, display, graphics, mods, controls
- **HD texture pack** compressed to ASTC and built into the app
- Remaster effects ported to Vulkan: ambient occlusion, bloom, motion blur, rebuilt shadows, film fill, frame generation
- Toggleable FPS counter: **MENU (≡) → Mods → On-screen stats**, or F4 on a Mac
- The app creates its own folder for saves and settings. An ISO you drop there is found and selected automatically

## What you need

- A Mac with Apple silicon, macOS 14 or later, with **Xcode**, **CMake** (3.28+), **Ninja** and **Python 3** (`brew install cmake ninja`)
- The launcher's two fonts, installed for your user: `brew install --cask font-barlow-semi-condensed font-jetbrains-mono`
- For iPhone / iPad: an Apple ID signed in to Xcode and a device running iOS 17 or later
- **Your own Enter the Matrix disc image: Xbox, USA, Rev 1** (about 5.2 GB `.iso`). The build checks the extracted `default.xbe`; any other version is rejected

## Setup with your own game files

All commands run from the repository root.

### 1. Put your disc image in place

Create a folder named exactly `Enter the Matrix (USA) (Rev 1)` in the repository root and put your image in it as `Enter the Matrix (USA) (Rev 1).iso`. The folder is ignored by git, so it is never committed.

### 2. Fetch dependencies

```sh
scripts/apple/fetch_deps.sh
```

This downloads MoltenVK, the HD texture source images and the launcher music into `game/out/deps/` (ignored by git). The libraries (SDL3, imgui, glslang, stb, astc-encoder) are fetched by CMake at configure time.

### 3. Translate the game from your disc

```sh
scripts/apple/prepare_game.sh "Enter the Matrix (USA) (Rev 1)/Enter the Matrix (USA) (Rev 1).iso"
```

This extracts `default.xbe` into `game/assets/`, checks it is the USA Rev 1 executable (SHA-1 `b0c5a9feebef7268e97ba7a32a2b3723785be690`) and generates the C++ code into `game/generated/`. Both folders are ignored by git; generated code comes from your disc and must not be shared.

### 4. Bake the HD texture pack (optional, about 2.5 GB)

```sh
scripts/apple/bake_hd_pack.sh
```

This compresses the HD textures to ASTC into `game/out/hdpack/hd.pack`. To skip it, build without HD textures: add `-DXBE_WITHOUT_HD_PACK=ON` to the Mac `cmake --preset macos` command, or run the iOS build as `XBE_WITHOUT_HD_PACK=ON scripts/apple/build_ios.sh`.

### 5a. Build for Mac

```sh
cd game
cmake --preset macos
ninja -C out/build/macos EnterTheMatrix
open out/build/macos/EnterTheMatrix.app
```

In the launcher choose **LOAD GAME FILE → CHOOSE ISO**, or copy the ISO into `~/Library/Application Support/Enter the Matrix Remastered/` and it is picked up automatically.

### 5b. Build for iPhone / iPad

1. Pick your signing team and a bundle id of your own (find the team ID in Xcode → Settings → Accounts, or at developer.apple.com → Membership).
2. Build and export:
   ```sh
   XBE_DEVELOPMENT_TEAM=<TEAMID> XBE_BUNDLE_ID=com.you.enterthematrix scripts/apple/build_ios.sh
   ```
   The result is `game/out/ios/Enter the Matrix.ipa` and an archive under `game/out/ios/`.
3. Install it on your device: see [Installing (sideloading) your build](#installing-sideloading-your-build).
4. Open the app once so it creates its folder, then copy your ISO to the device, either:
   - **Finder** → your iPhone → **Files** → drag the `.iso` onto **Enter the Matrix**, or the **Files** app → On My iPhone → Enter the Matrix, or
   - from the Mac:
     ```sh
     xcrun devicectl device copy to --device <DEVICE-ID> \
       --domain-type appDataContainer --domain-identifier <your bundle id> \
       --source "Enter the Matrix (USA) (Rev 1)/Enter the Matrix (USA) (Rev 1).iso" \
       --destination "Documents/Enter the Matrix (USA) (Rev 1).iso"
     ```
   The launcher switches to **GAME FILE: LOADED** within seconds. You can instead use **LOAD GAME FILE** to pick the ISO, or its folder, anywhere in Files.

## Quick start: one command for an iPhone / iPad IPA

If you only want the app on your own device, `scripts/apple/make_ipa.sh` does steps 2 to 5b in one go and leaves a signed `EnterTheMatrix.ipa` in the repository root:

1. Install Xcode, then `brew install cmake ninja && brew install --cask font-barlow-semi-condensed font-jetbrains-mono`.
2. Open Xcode → **Settings → Accounts**, add your Apple ID, select your team and click **Manage Certificates → + → Apple Development** (once).
3. Run, with the path of your own **Xbox USA Rev 1** disc image:
   ```sh
   scripts/apple/make_ipa.sh "/path/to/Enter the Matrix (USA) (Rev 1).iso"
   ```
   Options: `--no-hd` leaves out the HD textures (smaller and quicker), `--team TEAMID` picks the signing team when you have several, `--bundle-id com.you.enterthematrix` sets the bundle id. By default the team comes from your Apple Development certificate and the bundle id is `com.<team>.enterthematrix`.
4. Install `EnterTheMatrix.ipa` as below, then copy your ISO to the device (step 5b, item 4).

The first run downloads about 3 GB and bakes the HD pack, which takes a while; later runs reuse both.

## Installing (sideloading) your build

There are no downloadable IPAs. The app's executable contains game code translated from the disc, so every IPA is a personal build made from your own copy and is not for sharing. The game data (models, levels, sound, films) still comes from your ISO at run time, which is why the app needs the ISO even after it is built.

Once you have the IPA (`EnterTheMatrix.ipa` from the quick start, or `game/out/ios/Enter the Matrix.ipa`), install it with one of these:

- **devicectl (Xcode command line).** Connect the device by cable or the same Wi-Fi, turn on **Settings → Privacy & Security → Developer Mode** on the device, then:
  ```sh
  xcrun devicectl list devices
  xcrun devicectl device install app --device <DEVICE-ID> game/out/ios/EnterTheMatrix.xcarchive/Products/Applications/EnterTheMatrix.app
  ```
- **Xcode.** **Window → Devices and Simulators**, select the device, click **+** under Installed Apps and choose the `.ipa`.
- **AltStore / SideStore.** Copy the `.ipa` to the device and open it in AltStore or SideStore, which re-sign it with your Apple ID. A free Apple ID signs apps for 7 days only. The app asks for the Extended Virtual Addressing and Increased Memory Limit entitlements; if a re-signing tool drops them the game may fail to start, so the Xcode routes above are the safest.

The first launch may need **Settings → General → VPN & Device Management → trust** your developer certificate.

## Automated personal builds (GitHub Actions)

`.github/workflows/build-ios.yml` builds the IPA on **your own Mac** registered as a self-hosted runner, from a disc image already on that Mac. It never uploads the IPA (no artifacts, no releases); the IPA is copied to a folder on the runner.

1. In your fork: **Settings → Actions → Runners → New self-hosted runner**, choose macOS / ARM64 and follow the steps on a Mac that has Xcode signed in to your Apple account.
2. Set your team and bundle id (step 5b) and push.
3. **Actions → Personal iOS build (self-hosted) → Run workflow**, enter the absolute path of your `.iso` on that Mac, whether to include the HD pack, and the output folder (default `~/EnterTheMatrix-builds`).
4. The run summary prints the IPA's path. Install it as described above.

Only the repository owner can start it, and it never runs for pull requests or forks.

## Playing

- **≡** on the touch controller (or F1 on a Mac) opens the launcher over the game
- Saves live in the app folder under `hdd` (Files → Enter the Matrix → `hdd` on iOS)
- Quick save: Back + L3. Quick load: Back + R3
- If the game stutters on a phone, lower **Render resolution** to 100% or use the Remastered preset

## Repository layout

- `game/sdk/runtime/platform/apple/`: Apple platform layer (app shell, touch controller, layout, files, audio, frame generation)
- `game/sdk/cmake/XbeRecompApple.cmake`: Apple build
- `game/apple/`: Info.plists, entitlements, icon, launch screen
- `scripts/apple/`: dependency, preparation, pack and iOS build scripts
- The Windows build from the original project is kept unchanged

## Licence

MIT, see `LICENSE`. The recompiler SDK keeps its own licence in `game/sdk/LICENSE` and `game/sdk/THIRD_PARTY.txt`. This is a fan project, not affiliated with the game's owners. Enter the Matrix and related names and artwork belong to their respective owners.

---

**Thanks**

This project is a fork of [Enter the Matrix Remastered](https://github.com/TheRealAfsan/Enter-the-Matrix-Remastered) by TheRealAfsan (Twilight Orchard), which did all the work of the Windows remaster this Apple port is built on.[^1] Thanks also to TGP482 for the Xbox XBE Recomp tool[^2] and to the Real-ESRGAN team, whose upscaler made the HD textures possible.

[^1]: Original repository: <https://github.com/TheRealAfsan/Enter-the-Matrix-Remastered>
[^2]: Included under `game/sdk`, MIT licensed.
