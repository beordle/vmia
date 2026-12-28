#!/bin/sh
# Build a standalone, rootfs-decoupled Android APK (com.vmia.ios) that bundles only libvmia.so.
# Usage: sh android/vmia-ios/build_apk.sh [VMIA_BIN] [OUT_APK]
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
VMIA_BIN="${1:-/tmp/vmia-android-api29/vmia}"
OUT_APK="${2:-/tmp/vmia-ios-debug.apk}"

SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BT="$(ls -d "$SDK"/build-tools/* | sort -V | tail -n 1)"
PLAT="$(ls -d "$SDK"/platforms/android-* | sort -V | tail -n 1)"
ANDROID_JAR="$PLAT/android.jar"

if [ ! -f "$VMIA_BIN" ]; then
    echo "Building Android API 29 vmia binary first..."
    sh "$REPO_ROOT/runtime/tools/build_android.sh" /tmp/vmia-android-api29 --api 29
    VMIA_BIN=/tmp/vmia-android-api29/vmia
fi

WORK="/tmp/vmia-apk-build"
rm -rf "$WORK"
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/apk/lib/arm64-v8a"

echo "[1/5] Compiling Java sources..."
javac -source 11 -target 11 -classpath "$ANDROID_JAR" \
    -d "$WORK/classes" \
    "$SCRIPT_DIR/src/com/vmia/ios/MainActivity.java"

echo "[2/5] Dexing with d8..."
"$BT/d8" --min-api 28 --lib "$ANDROID_JAR" --output "$WORK/dex" \
    "$WORK/classes/com/vmia/ios/"*.class

echo "[3/5] Linking manifest & resources with aapt2..."
"$BT/aapt2" link \
    -I "$ANDROID_JAR" \
    --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
    -o "$WORK/unsigned.apk"

echo "[4/5] Packaging classes.dex, libvmia.so and libvmia_ahb.so..."
cp "$WORK/dex/classes.dex" "$WORK/apk/classes.dex"
cp "$VMIA_BIN" "$WORK/apk/lib/arm64-v8a/libvmia.so"
chmod 755 "$WORK/apk/lib/arm64-v8a/libvmia.so"

NDK_CC=""
for d in "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" "$SDK"/ndk/*; do
    [ -d "$d" ] || continue
    for c in "$d"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang; do
        if [ -x "$c" ]; then NDK_CC="$c"; break 2; fi
    done
done
if [ -n "$NDK_CC" ] && [ -f "$SCRIPT_DIR/jni/vmia_ahb_jni.c" ]; then
    "$NDK_CC" -O2 -shared -fPIC \
        "$SCRIPT_DIR/jni/vmia_ahb_jni.c" \
        -landroid -o "$WORK/apk/lib/arm64-v8a/libvmia_ahb.so"
    chmod 755 "$WORK/apk/lib/arm64-v8a/libvmia_ahb.so"
    (cd "$WORK/apk" && zip -q -r "$WORK/unsigned.apk" classes.dex lib/arm64-v8a/libvmia.so lib/arm64-v8a/libvmia_ahb.so)
else
    (cd "$WORK/apk" && zip -q -r "$WORK/unsigned.apk" classes.dex lib/arm64-v8a/libvmia.so)
fi

echo "[5/5] Aligning & signing APK..."
"$BT/zipalign" -f 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"

KEYSTORE="$HOME/.android/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
    mkdir -p "$(dirname "$KEYSTORE")"
    keytool -genkey -v -keystore "$KEYSTORE" -storepass android -alias androiddebugkey \
        -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi

"$BT/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-pass pass:android \
    --key-pass pass:android \
    --ks-key-alias androiddebugkey \
    --out "$OUT_APK" \
    "$WORK/aligned.apk"

ls -lh "$OUT_APK"
echo "Built APK: $OUT_APK"
