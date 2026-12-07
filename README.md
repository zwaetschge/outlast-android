# Outlast for Android (Clean-Room ARM64 Dual-Mode: Lazy JIT + Self-Build AOT)

*[Deutsche Version (README.de.md)](README.de.md)*

Clean-room Android ARM64 (`arm64-v8a`) runtime and launcher for the Linux x86-64 edition of **Outlast** (`OLGame.x86_64`, Unreal Engine 3).

> **Bring Your Own Game (BYOG):** This repository and the prebuilt Lazy-JIT APK contain **zero copyrighted game files, binaries, shaders, or assets**. You must supply your own legal Linux copy of Outlast (`Binaries/Linux/OLGame.x86_64`, `Engine/`, `OLGame/`) via the built-in Storage Access Framework (SAF) importer.

## Dual-Mode Execution (Lazy JIT + Self-Build AOT)

This port supports **both** execution modes from the same codebase:

| Mode | Output APK | Game Files Needed to Build? | How It Works |
|---|---|---|---|
| **Clean-Room Lazy JIT** (Default / Public Release) | `Outlast-Android-Lazy-<ver>.apk` | **No** (100% clean-room) | Compiles x86-64 functions from `OLGame.x86_64` on-device via Cranelift ARM64 on demand and persists them in `<user>/jit_cache/` (ASLR-safe). |
| **Self-Build AOT** (With Lazy-JIT Fallback) | `Outlast-Android-AOT-<ver>.apk` | **Yes** (your local `OLGame.x86_64`) | Cross-compiles all `.symtab` functions in your own `OLGame.x86_64` to relocatable ARM64 machine code on PC (`ol-aot`) and embeds the uncompressed AOT bundle (`assets/aot/oljit-v1-aarch64-<sha16>.bin`) for zero-stutter startup. Any unharvested or dynamic target automatically falls back to the on-device Lazy JIT. |

## Highlights

- **Cranelift ARM64 Compiler (`jit/`)**:
  - Clean-room x86-64 → ARM64 Cranelift backend supporting both on-device Lazy JIT (with persistent ASLR-safe `jit_cache`) and offline host AOT cross-compilation (`ol-aot`).
  - Zero-copy `AAssetManager` AOT preloading on startup with seamless on-device Lazy-JIT fallback for any unharvested function.
- **Desktop OpenGL 3.2 Core → OpenGL ES 3.2 Bridge (`runtime/src/gl_bridge.c`)**:
  - Real-time `#version 150` → `#version 320 es` GLSL translator (zero shader compile errors across 18,750+ UE3 shaders).
  - Dual-context EGL surfaceless handling (`SharedContext` + `RenderingContext`) synchronized with SDL2 TLS.
  - Zero-copy hardware `GL_TEXTURE_SWIZZLE_R/B` for `GL_BGRA` 2D/3D textures & Color Grading LUTs, `GL_RG8_SNORM` normal-map handling, MRT slot remapping, and O(1) VAO shadow-state guarding for Adreno GPUs.
- **Native Audio, Gamepad & Touch Controls**:
  - Wwise audio callback bridge over SDL2 OpenSL ES (48 kHz 5.1/stereo).
  - Native USB, Bluetooth, and built-in handheld gamepads via SDL2 `GameController` (with corrected non-inverted vertical right-stick look).
  - Optional translucent FPS touch overlay (left virtual stick, right-half drag look, Use/Jump/Crouch/Sprint/Camcorder/Night Vision/Battery/Pause) that automatically hides when gamepad input is detected and reappears on touch.
- **Localized Launcher & SAF Importer (`android/`)**:
  - Automatic English (`res/values/strings.xml`) and German (`res/values-de/strings.xml`) UI, importer progress, and error dialogs following the Android system language.
  - Resolution presets (`1280×720`, `1600×900`, `1920×1080`), skip-startup-movies option, and touch-overlay toggle.

## Verified Hardware Results

Tested on **AYN Odin3** (Snapdragon 8 Elite / Adreno 830, Android 15, OpenGL ES 3.2 `V@0800.72`) at `1280×720`:
- **59–62 FPS** (hitting UE3's 62 FPS frame cap) in-game at Mount Massive Asylum (intro drive, camcorder, night vision, courtyard exploration).
- **0 GLES errors** and **0 shader compile errors**.

| Courtyard (62 FPS) | Night Vision Camcorder (61.6 FPS) |
|---|---|
| ![Asylum Courtyard](docs/images/odin3_asylum_courtyard.jpg) | ![Night Vision](docs/images/odin3_night_vision.jpg) |

## Building

Requires Docker with the Android NDK + Rust (`aarch64-linux-android`) toolchain image (`fc2-build:1`, override via `OL_BUILD_IMAGE`):

### 1. Clean-Room Lazy-JIT APK (Zero Game Files)

```bash
./build.sh
# or explicitly:
./build.sh --lazy
```

Produces:
- `out/Outlast-Android-Lazy-<version>.apk`
- `out/SHA256SUMS.txt`

### 2. Self-Build AOT APK (Eliminates First-Run JIT Compilation)

Pass either your Outlast Linux installation directory or the `OLGame.x86_64` binary directly:

```bash
./build.sh --aot /path/to/Outlast
# or:
./build.sh --aot /path/to/Outlast/Binaries/Linux/OLGame.x86_64
```

What this does automatically:
1. Runs `scripts/audit-clean-tree.py` to ensure the repository stays clean.
2. Builds the host `ol-aot` cross-compiler (`jit/src/bin/ol_aot.rs`) and compiles all functions from your `OLGame.x86_64` to a relocatable ARM64 bundle (`oljit-v1-aarch64-<sha16>.bin`) in parallel across all CPU cores.
3. Packages the uncompressed AOT bundle into `out/Outlast-Android-AOT-<version>.apk` + `out/SHA256SUMS.txt` (keeping Lazy-JIT fallback active for any dynamically reached/unharvested targets).
4. Automatically removes the temporary `android/app/src/main/assets/aot/` directory when finished so your git tree remains 100% clean-room.

> **Important:** Do **not** distribute your Self-Build AOT APK publicly, as its embedded AOT bundle is compiled from your personal copy of `OLGame.x86_64`.

### Running Clean-Room Audit & JIT/AOT Tests

```bash
python3 scripts/audit-clean-tree.py
cd jit && cargo test
```

## License

MIT — see [LICENSE](LICENSE).
