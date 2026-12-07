#!/usr/bin/env bash
# Reproducible Dual-Mode Android APK builder for Outlast (arm64-v8a).
#
# Modes:
#   ./build.sh [--lazy]                      Build 100% clean-room Lazy-JIT APK (0 game files)
#   ./build.sh --aot <OLGame.x86_64|gameDir> Build Self-Build AOT APK from your own legal copy
#                                            (precompiles all ELF64 functions to ARM64 ahead-of-time,
#                                             with automatic Lazy-JIT fallback for unharvested targets)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
VERSION="${OL_VERSION:-$(sed -n 's/.*versionName = "\(.*\)".*/\1/p' "$ROOT/android/app/build.gradle.kts" | head -n 1)}"
IMAGE="${OL_BUILD_IMAGE:-fc2-build:1}"
MODE="lazy"
AOT_INPUT=""
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"

usage() {
    cat <<'EOF'
Usage:
  ./build.sh [--lazy]
      Build the 100% clean-room Lazy-JIT APK (out/Outlast-Android-Lazy-<version>.apk).

  ./build.sh --aot <path/to/OLGame.x86_64 | path/to/Outlast-game-dir>
      Self-Build AOT APK (out/Outlast-Android-AOT-<version>.apk):
      Cross-compiles every function in your own OLGame.x86_64 to relocatable ARM64
      machine code on the host and embeds the AOT bundle into the APK (with automatic
      on-device Lazy-JIT fallback for any unharvested/dynamic target).

Environment overrides:
  OL_BUILD_IMAGE       Docker toolchain image (default: fc2-build:1)
  OL_KEYSTORE          Optional path to release keystore inside container (/w/...)
  OL_KEYSTORE_PASSWORD Keystore password
  OL_KEY_ALIAS         Key alias
  OL_KEY_PASSWORD      Key password
  JOBS                 Parallel compilation jobs (default: nproc)
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --lazy)
            MODE="lazy"
            shift
            ;;
        --aot)
            MODE="aot"
            if [ $# -lt 2 ]; then
                echo "ERROR: --aot requires <path/to/OLGame.x86_64 | gameDir>" >&2
                exit 2
            fi
            AOT_INPUT="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument '$1'" >&2
            usage
            exit 2
            ;;
    esac
done

AOT_ASSET_DIR="$ROOT/android/app/src/main/assets/aot"
cleanup_aot() {
    rm -rf "$AOT_ASSET_DIR"
}
trap cleanup_aot EXIT

# Always start from a clean assets/aot directory and verify clean-room repo hygiene.
cleanup_aot
python3 "$ROOT/scripts/audit-clean-tree.py"

if [ "$MODE" = "aot" ]; then
    if [ -d "$AOT_INPUT" ]; then
        if [ -f "$AOT_INPUT/Binaries/Linux/OLGame.x86_64" ]; then
            AOT_INPUT="$AOT_INPUT/Binaries/Linux/OLGame.x86_64"
        elif [ -f "$AOT_INPUT/OLGame.x86_64" ]; then
            AOT_INPUT="$AOT_INPUT/OLGame.x86_64"
        fi
    fi
    if [ ! -f "$AOT_INPUT" ]; then
        echo "ERROR: OLGame.x86_64 not found at '$AOT_INPUT'" >&2
        exit 1
    fi
    AOT_INPUT_ABS="$(cd "$(dirname "$AOT_INPUT")" && pwd)/$(basename "$AOT_INPUT")"
    AOT_DIR_HOST="$(dirname "$AOT_INPUT_ABS")"
    AOT_FILE_BASE="$(basename "$AOT_INPUT_ABS")"
    mkdir -p "$AOT_ASSET_DIR"

    echo "==> [0/3] Cross-compiling Self-Build ARM64 AOT bundle from $AOT_INPUT_ABS"
    docker run --rm \
        -v "$ROOT:/w" \
        -v "$AOT_DIR_HOST:/game_in:ro" \
        -w /w/jit "$IMAGE" \
        bash -c "cargo build --release --bin ol-aot && ./target/release/ol-aot /game_in/$AOT_FILE_BASE --arch aarch64 --jobs $JOBS --out /w/android/app/src/main/assets/aot"
    ls -lh "$AOT_ASSET_DIR"
fi

echo "==> [1/3] Building Cranelift ARM64 runtime library (liboljit.a)"
docker run --rm -v "$ROOT:/w" -w /w/jit "$IMAGE" \
    cargo build --release --target aarch64-linux-android --lib

echo "==> [2/3] Cross-compiling libmain.so + libSDL2.so (arm64-v8a)"
docker run --rm -e JOBS="$JOBS" -v "$ROOT:/w" -w /w "$IMAGE" bash /w/tools/build_android_so.sh

echo "==> [3/3] Assembling signed Android APK (mode=$MODE)"
python3 "$ROOT/tools/make_icon.py"
if [ -z "${OL_KEYSTORE:-}" ]; then
    mkdir -p "$ROOT/work"
    if [ ! -f "$ROOT/work/release.keystore" ]; then
        docker run --rm -v "$ROOT:/w" "$IMAGE" \
            keytool -genkeypair -v -keystore /w/work/release.keystore -storepass android -keypass android \
            -alias outlast -keyalg RSA -keysize 2048 -validity 10000 \
            -dname "CN=OutlastAndroid, O=LocalBuild" >/dev/null 2>&1
    fi
    OL_KEYSTORE="/w/work/release.keystore"
    OL_KEYSTORE_PASSWORD="android"
    OL_KEY_ALIAS="outlast"
    OL_KEY_PASSWORD="android"
fi

docker run --rm -v "$ROOT:/w" -w /w/android \
    -e ANDROID_HOME=/sdk -e ANDROID_SDK_ROOT=/sdk \
    -e OL_KEYSTORE="$OL_KEYSTORE" \
    -e OL_KEYSTORE_PASSWORD="${OL_KEYSTORE_PASSWORD:-}" \
    -e OL_KEY_ALIAS="${OL_KEY_ALIAS:-}" \
    -e OL_KEY_PASSWORD="${OL_KEY_PASSWORD:-}" \
    "$IMAGE" \
    bash -c 'echo "sdk.dir=/sdk" > local.properties && rm -rf app/build/outputs/apk app/build/intermediates/assets && ./gradlew assembleRelease --no-daemon'

mkdir -p "$ROOT/out"
if [ "$MODE" = "aot" ]; then
    OUT_NAME="Outlast-Android-AOT-${VERSION}.apk"
else
    OUT_NAME="Outlast-Android-Lazy-${VERSION}.apk"
fi
cp "$ROOT/android/app/build/outputs/apk/release/app-release.apk" "$ROOT/out/$OUT_NAME"
rm -f "$ROOT/out/$OUT_NAME.idsig"
(cd "$ROOT/out" && sha256sum "$OUT_NAME" > SHA256SUMS.txt)

# Verify clean-room Lazy APK contains zero AOT blobs.
if [ "$MODE" = "lazy" ]; then
    AOT_ENTRIES=$(python3 -c "import zipfile,sys; z=zipfile.ZipFile(sys.argv[1]); print(sum(1 for n in z.namelist() if n.startswith('assets/aot/')))" "$ROOT/out/$OUT_NAME")
    if [ "$AOT_ENTRIES" -ne 0 ]; then
        echo "ERROR: Lazy-JIT APK unexpectedly contains $AOT_ENTRIES AOT asset(s)" >&2
        exit 1
    fi
fi

ls -lh "$ROOT/out/$OUT_NAME"
cat "$ROOT/out/SHA256SUMS.txt"
