# Outlast für Android (Clean-Room ARM64 Dual-Mode: Lazy JIT + Self-Build AOT)

*[English Version (README.md)](README.md)*

Clean-Room Android-ARM64-Runtime (`arm64-v8a`) und Launcher für die Linux-x86-64-Version von **Outlast** (`OLGame.x86_64`, Unreal Engine 3).

> **Bring Your Own Game (BYOG):** Dieses Repository und die vorgefertigte Lazy-JIT-APK enthalten **keinerlei urheberrechtlich geschützte Spieldateien, Binaries, Shader oder Assets**. Du benötigst deine eigene legale Linux-Kopie von Outlast (`Binaries/Linux/OLGame.x86_64`, `Engine/`, `OLGame/`) und importierst sie über den eingebauten Storage-Access-Framework-(SAF-)Importer.

## Dual-Mode-Ausführung (Lazy JIT + Self-Build AOT)

Dieser Port unterstützt **beide** Modi aus derselben Codebasis:

| Modus | Ergebnis-APK | Spieldateien beim Build nötig? | Funktionsweise |
|---|---|---|---|
| **Clean-Room Lazy JIT** (Standard / Public Release) | `Outlast-Android-Lazy-<ver>.apk` | **Nein** (100 % Clean-Room) | Kompiliert x86-64-Funktionen aus `OLGame.x86_64` direkt auf dem Gerät per Cranelift ARM64 bei Bedarf und speichert sie ASLR-sicher in `<user>/jit_cache/`. |
| **Self-Build AOT** (mit Lazy-JIT-Fallback) | `Outlast-Android-AOT-<ver>.apk` | **Ja** (deine lokale `OLGame.x86_64`) | Cross-kompiliert alle `.symtab`-Funktionen deiner eigenen `OLGame.x86_64` vorab auf dem PC (`ol-aot`) in ein relokierbares ARM64-AOT-Bundle (`assets/aot/oljit-v1-aarch64-<sha16>.bin`) für ruckelfreien Erststart. Nicht erfasste/dynamische Sprungziele fallen automatisch nahtlos auf den On-Device Lazy JIT zurück. |

## Highlights

- **Cranelift-ARM64-Compiler (`jit/`)**:
  - Clean-Room x86-64 → ARM64 Cranelift-Backend für On-Device Lazy JIT (inkl. persistentem, ASLR-sicherem `jit_cache`) und Offline-Host-AOT-Cross-Kompilierung (`ol-aot`).
  - Zero-Copy-AOT-Preload beim Start über Android `AAssetManager` mit automatischem Lazy-JIT-Fallback für nicht vorab kompilierte Funktionen.
- **Desktop OpenGL 3.2 Core → OpenGL ES 3.2 Bridge (`runtime/src/gl_bridge.c`)**:
  - Echtzeit-GLSL-Übersetzer `#version 150` → `#version 320 es` (0 Shader-Kompilierfehler bei über 18.750 UE3-Shadern).
  - Dual-Context-EGL-Handling (`SharedContext` + `RenderingContext`) synchronisiert mit SDL2-TLS.
  - Zero-Copy Hardware-`GL_TEXTURE_SWIZZLE_R/B` für `GL_BGRA` 2D/3D-Texturen & Color-Grading-LUTs, `GL_RG8_SNORM`-Normal-Maps, MRT-Slot-Remapping und O(1)-VAO-Guard für Adreno-GPUs.
- **Natives Audio, Gamepad & Touch-Steuerung**:
  - Wwise-Audio-Callback-Bridge über SDL2 OpenSL ES (48 kHz 5.1/Stereo).
  - Native USB-, Bluetooth- und Handheld-Controller über SDL2 `GameController` (mit korrigierter, nicht-invertierter vertikaler Kamera).
  - Optionales halbtransparentes FPS-Touch-Overlay, das sich bei Gamepad-Eingabe automatisch ausblendet und bei Touch wieder erscheint.
- **Zweisprachiger Launcher & SAF-Importer (`android/`)**:
  - Automatisch auf Englisch (`res/values/strings.xml`) und Deutsch (`res/values-de/strings.xml`) entsprechend der Android-Systemsprache.
  - Auflösungs-Presets (`1280×720`, `1600×900`, `1920×1080`), Option zum Überspringen der Intro-Videos und Touch-Overlay-Schalter.

## Verifizierte Hardware-Ergebnisse

Getestet auf **AYN Odin3** (Snapdragon 8 Elite / Adreno 830, Android 15, OpenGL ES 3.2 `V@0800.72`) in `1280×720`:
- **59–62 FPS** (am 62-FPS-Limit der UE3) im Spiel im Mount Massive Asylum (Intro-Fahrt, Camcorder, Nachtsicht, Innenhof).
- **0 GLES-Fehler** und **0 Shader-Kompilierfehler**.

| Innenhof (62 FPS) | Nachtsicht-Camcorder (61,6 FPS) |
|---|---|
| ![Asylum Courtyard](docs/images/odin3_asylum_courtyard.jpg) | ![Night Vision](docs/images/odin3_night_vision.jpg) |

## Selbst bauen (Building)

Voraussetzung ist Docker mit dem Android-NDK- + Rust-(`aarch64-linux-android`)-Toolchain-Image (`fc2-build:1`, überschreibbar per `OL_BUILD_IMAGE`):

### 1. Clean-Room Lazy-JIT-APK (ohne Spieldateien)

```bash
./build.sh
# oder explizit:
./build.sh --lazy
```

Erzeugt:
- `out/Outlast-Android-Lazy-<version>.apk`
- `out/SHA256SUMS.txt`

### 2. Self-Build AOT-APK (maximale Erststart-Performance ohne JIT-Ruckler)

Übergib entweder deinen Linux-Outlast-Spielordner oder direkt die Datei `OLGame.x86_64`:

```bash
./build.sh --aot /pfad/zu/Outlast
# oder:
./build.sh --aot /pfad/zu/Outlast/Binaries/Linux/OLGame.x86_64
```

Ablauf (vollautomatisch in einem Befehl):
1. Prüft das Repository per `scripts/audit-clean-tree.py`.
2. Baut den Host-AOT-Cross-Compiler `ol-aot` (`jit/src/bin/ol_aot.rs`) und kompiliert alle Funktionen deiner `OLGame.x86_64` parallel auf allen CPU-Kernen in ein relokierbares ARM64-AOT-Bundle (`oljit-v1-aarch64-<sha16>.bin`).
3. Packt das unkomprimierte AOT-Bundle in `out/Outlast-Android-AOT-<version>.apk` + `out/SHA256SUMS.txt` (mit aktivem Lazy-JIT-Fallback für dynamische/nicht vorab erfasste Sprungziele).
4. Löscht das temporäre Verzeichnis `android/app/src/main/assets/aot/` nach dem Build automatisch wieder, damit dein Git-Baum 100 % Clean-Room bleibt.

> **Wichtiger Hinweis:** Bitte teile deine selbst gebaute AOT-APK **nicht** öffentlich, da das eingebettete AOT-Bundle aus deiner persönlichen Kopie von `OLGame.x86_64` erzeugt wurde.

### Clean-Room-Audit & JIT/AOT-Tests ausführen

```bash
python3 scripts/audit-clean-tree.py
cd jit && cargo test
```

## Lizenz

MIT — siehe [LICENSE](LICENSE).
