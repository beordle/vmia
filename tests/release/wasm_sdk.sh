#!/bin/sh
# Install the release tarball in a fresh consumer, without registry access or lifecycle scripts.
set -eu
version=${1:?expected release version}
archive=${2:?expected SDK archive}
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
archive=$(cd "$(dirname "$archive")" && pwd)/$(basename "$archive")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
cd "$work"
printf '{"private":true}\n' >package.json
npm install --offline --ignore-scripts --no-audit --no-fund --no-package-lock "$archive"
sdk=node_modules/@vmia/runtime
commit=$(git -C "$root" rev-parse HEAD)
test "$(cat "$sdk/BUILD-INFO")" = "vmia $version ($commit)"
python3 "$root/tests/release/check_distribution.py" --package "$sdk"
grep -q "LICENSES/virglrenderer.txt" "$sdk/THIRD_PARTY_NOTICES.md"
grep -q "LICENSES/zig.txt" "$sdk/THIRD_PARTY_NOTICES.md"
mkdir -p root/bin
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie -Wl,-z,max-page-size=4096 \
    "$root/tests/perf/hello.c" -o root/bin/hello
ln -s hello root/bin/sh
sh "$root/runtime/tools/build_web.sh" --sdk "$sdk" root site
grep -q 'Michael Ringgaard' site/LICENSES.txt
grep -q 'Yann Collet' site/LICENSES.txt
cp "$root/tests/release/test_wasm_sdk.mjs" .
# It runs a guest in vmia.wasm: within a limit (tests/wasm/bounded.py), and a hang fails by name.
status=0
python3 "$root/tests/wasm/bounded.py" 1800 "$work/.ended" node test_wasm_sdk.mjs "$version" "$commit" "$root" || status=$?
if [ -e "$work/.ended" ]; then
    printf '%s\n' 'wasm: SDK: test_wasm_sdk.mjs did not end in 1800 s, ended'
fi
exit "$status"
