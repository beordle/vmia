#!/bin/sh
# Build the native bridge's test application, an APK whose only library is arm64's.
# Usage: sh tests/android/bridge_app/build.sh OUT FRAMEWORK_RES R8_JAR
# FRAMEWORK_RES is an image's system/framework/framework-res.apk, whose attributes aapt needs. R8_JAR
# is R8 (its D8 makes the dex; ../run_bridge.sh says which). Needs a JDK 11 or later with jarsigner
# and keytool, aapt and zig; no Android SDK or NDK: the Android classes are declared in
# stubs/android.txt, and the library links against empty shells of the system libraries it needs.
# Writes OUT/bridge_app.apk.
set -eu
[ $# -eq 3 ] || { echo "usage: $0 OUT FRAMEWORK_RES R8_JAR" >&2; exit 2; }
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
mkdir -p "$out/stubs" "$out/classes" "$out/apk/lib/arm64-v8a" "$out/shells"
rm -f "$out/bridge_app.apk"

grep -v '^#' "$here/stubs/android.txt" | while read -r name rest; do
    mkdir -p "$out/stubs/$(dirname "$(echo "$name" | tr . /)")"
    printf 'package %s;\npublic class %s %s\n' "${name%.*}" "${name##*.}" "$rest" >"$out/stubs/$(echo "$name" | tr . /).java"
done
# shellcheck disable=SC2046 # one path per word; paths contain no spaces
javac --release 8 -Xlint:-options -d "$out/stub-classes" $(find "$out/stubs" -name '*.java')
javac --release 8 -Xlint:-options -encoding UTF-8 -cp "$out/stub-classes" -d "$out/classes" "$here/BridgeTest.java"
# shellcheck disable=SC2046
java -cp "$3" com.android.tools.r8.D8 --min-api 24 --lib "$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")" \
    --classpath "$out/stub-classes" --output "$out/apk" $(find "$out/classes" -name '*.class')

shell() { # LIBRARY NAME...
    library=$1
    shift
    for name in "$@"; do echo "void $name(void) {}"; done >"$out/shells/$library.c"
    "${ZIG:-zig}" cc -target aarch64-linux-musl -w -shared -fPIC -nostdlib -fno-builtin -Wl,-soname,"$library.so" \
        "$out/shells/$library.c" -o "$out/shells/$library.so"
}
shell libc memcpy memmove memset malloc free snprintf
shell libm cbrt floor sqrt sin exp pow
shell liblog __android_log_print
java_home=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
# musl's headers, for the declarations: with -nostdlib zig gives none.
headers=$("${ZIG:-zig}" env | sed -n 's/^.*lib_dir[" ]*[=:] *"\(.*\)".*$/\1/p')/libc/include
"${ZIG:-zig}" cc -target aarch64-linux-musl -isystem "$headers/aarch64-linux-musl" -isystem "$headers/generic-musl" -O2 -shared -fPIC -nostdlib -fno-stack-protector -Wall -Wextra -Werror \
    -I "$java_home/include" -I "$java_home/include/linux" -Wl,-soname,libbridgeapp.so -Wl,--no-undefined -Wl,-z,max-page-size=4096 \
    "$here/bridge_app.c" "$out/shells/libc.so" "$out/shells/libm.so" "$out/shells/liblog.so" \
    -o "$out/apk/lib/arm64-v8a/libbridgeapp.so"

aapt package -f -M "$here/AndroidManifest.xml" -I "$2" -F "$out/bridge_app.apk"
(cd "$out/apk" && aapt add "$out/bridge_app.apk" classes.dex lib/arm64-v8a/libbridgeapp.so >/dev/null)
# A key of this build's own. The signature is the JAR one, which Android 10 takes.
[ -f "$out/key.jks" ] || keytool -genkeypair -keystore "$out/key.jks" -storepass bridgeapp -keypass bridgeapp -alias app \
    -keyalg RSA -keysize 2048 -validity 10000 -dname CN=bridgeapp 2>/dev/null
jarsigner -keystore "$out/key.jks" -storepass bridgeapp "$out/bridge_app.apk" app >"$out/jarsigner.log"
echo "built $out/bridge_app.apk"
