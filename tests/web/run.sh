#!/bin/sh
# The browser page (refactor/39-terminals.md, section 6) in headless Chromium: builds the static
# directory (runtime/tools/build_web.sh) from VMIA_TEST_ROOTFS, serves it with
# runtime/embed/web/serve.mjs, cross-origin isolated and not, and drives it with Playwright
# (tests/web/page.mjs): a login shell's prompt, `ls / | wc -l`, `printf %.3f`, ^C of `sleep 10`, a
# paste, a resize, a screenshot (BUILD_DIR/page.png, device scale factor 1), and a fetch through a
# Wisp relay (?wisp=; runtime/embed/wisp/server.mjs); then, not isolated, the code made ahead of
# time (refactor/39-aot.md, section 10): two visits in one browser, the first fetching the shipped
# image's modules and translating what the interpreter ran, the second taking all of it from
# IndexedDB, and a busybox workload timed against the interpreter alone (?aot=off).
#
#   sh tests/web/run.sh BUILD_DIR
#
# Needs zig (ZIG), python3, Node (NODE), VMIA_TEST_ROOTFS, and Playwright with its Chromium: the
# package directory in PLAYWRIGHT, default: playwright in Node's global modules. Without one of
# them it says what it skipped and exits 0. Exits 1 when a step failed.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh tests/web/run.sh BUILD_DIR' >&2
    exit 2
fi
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)

skip() {
    printf 'web: %s: skipped\n' "$1"
    exit 0
}
node=${NODE:-$(command -v node || :)}
[ -n "$node" ] && "$node" --version >/dev/null 2>&1 || skip 'no Node (NODE)'
root=${VMIA_TEST_ROOTFS:-}
[ -n "$root" ] && [ -x "$root/bin/busybox" ] || skip 'no VMIA_TEST_ROOTFS with /bin/busybox'
playwright=${PLAYWRIGHT:-}
if [ -z "$playwright" ]; then
    npm=$(dirname -- "$node")/npm
    global=$("$npm" root -g 2>/dev/null || :)
    playwright=$global/playwright
fi
[ -f "$playwright/index.mjs" ] || skip "no Playwright ($playwright; PLAYWRIGHT names it)"
# Its Chromium, where Playwright looks for it.
chromium=$(cd "$out" && "$node" --input-type=module -e '
const {chromium} = await import(process.argv[1]);
const {existsSync} = await import("node:fs");
const path = chromium.executablePath();
process.stdout.write(existsSync(path) ? path : "");' "$playwright/index.mjs" 2>/dev/null || :)
[ -n "$chromium" ] || skip "no Chromium for Playwright (PLAYWRIGHT_BROWSERS_PATH)"

sh "$repo/runtime/tools/build_web.sh" "$root" "$out/site"
"$node" "$repo/tests/web/page.mjs" "$playwright" "$out/site" "$out"
