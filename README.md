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

- A Mac with Apple silicon, macOS 14 or later, with **Xcode**, **CMake** (3.25+), **Ninja** and **Python 3** (`brew install cmake ninja`)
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

1. Set your own bundle id and team: `PRODUCT_BUNDLE_IDENTIFIER` and `DEVELOPMENT_TEAM` in `game/sdk/cmake/XbeRecompApple.cmake`, and `teamID` in `game/apple/ExportOptions.plist`.
2. Build and export:
   ```sh
   scripts/apple/build_ios.sh
   ```
   The result is `game/out/ios/Enter the Matrix.ipa` and an archive under `game/out/ios/`.
3. Install on a connected device:
   ```sh
   xcrun devicectl list devices
   xcrun devicectl device install app --device <DEVICE-ID> game/out/ios/EnterTheMatrix.xcarchive/Products/Applications/EnterTheMatrix.app
   ```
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
