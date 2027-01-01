#!/bin/sh
# The browser page (refactor/39-terminals.md, section 6) in headless Chromium, Firefox and WebKit
# (each that Playwright has; ENGINES=chromium,... picks some): builds the static
# directory (runtime/tools/build_web.sh) from VMIA_TEST_ROOTFS, serves it with
# runtime/embed/web/serve.mjs, cross-origin isolated and not, and drives it with Playwright
# (tests/web/page.mjs): a login shell's prompt, `ls / | wc -l`, `printf %.3f`, ^C of `sleep 10`, a
# paste, a resize, a screenshot (BUILD_DIR/page.png, device scale factor 1), and a fetch through a
# Wisp relay (?wisp=; runtime/embed/wisp/server.mjs); then, not isolated, that the first prompt waits
# for the compressed root file system and for no module made ahead of time; the code made ahead of
# time (refactor/39-aot.md, section 10): two visits in one browser, the first fetching the shipped
# image's modules and translating what the interpreter ran, the second asking the server for none of
# it (the page's store has what it translated, the browser's cache the shipped modules, with their
# machine code: tests/web/code_cache.mjs), and a busybox workload timed against the interpreter alone (?aot=off); then the desktop
# with each renderer, a Wayland client of its own (tests/web/wl_window.c) in a copy of the root
# file system (BUILD_DIR/root, with /usr/local/bin/wl_window), and the instance's screen
# (tests/android/screen.c, /usr/local/bin/android-screen: its framebuffer, a click, two touches);
# and Push Back: the page's shell
# snapshotted in the page and restored by a native vmia (runtime/tools/build_linux.sh, in
# BUILD_DIR/native), where it goes on (refactor/11-snapshot.md); and Save and Load: the page's shell
# and the counter (tests/matrix/counter.c) saved as session.vmia-snap and restored natively with no
# --root, and the native counter's snapshot loaded in the page (tests/web/page.mjs says which).
#
#   sh tests/web/run.sh BUILD_DIR
#
# First the wisp.me homepage (tests/website/home.mjs: website/ at 390 and 1280 px, both languages;
# screenshots in BUILD_DIR/website-shots), which needs no VMIA_TEST_ROOTFS.
#
# Needs zig (ZIG), python3, Node (NODE), VMIA_TEST_ROOTFS, and Playwright with a browser: the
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
playwright=${PLAYWRIGHT:-}
if [ -z "$playwright" ]; then
    npm=$(dirname -- "$node")/npm
    global=$("$npm" root -g 2>/dev/null || :)
    playwright=$global/playwright
fi
[ -f "$playwright/index.mjs" ] || skip "no Playwright ($playwright; PLAYWRIGHT names it)"
# Its browsers, where Playwright looks for them: page.mjs says of each engine that is missing
# "ENGINE: skipped: ENGINE not installed"; with none at all the check is skipped.
browsers=$(cd "$out" && "$node" --input-type=module -e '
const playwright = await import(process.argv[1]);
const {existsSync} = await import("node:fs");
process.stdout.write(["chromium", "firefox", "webkit"].filter(name => existsSync(playwright[name].executablePath())).join(","));' \
    "$playwright/index.mjs" 2>/dev/null || :)
[ -n "$browsers" ] || skip "no browser for Playwright (PLAYWRIGHT_BROWSERS_PATH)"

zig=${ZIG:-zig}

# The wisp.me homepage (website/; refactor/51-release.md, section 4.3), which needs no root file
# system: built by website/build.py, served through its Worker, in Chromium.
case ",$browsers," in
    *,chromium,*)
        python3 "$repo/website/build.py" "$out/website" || exit 1
        "$node" "$repo/tests/website/home.mjs" "$playwright" "$out/website" "$out/website-shots" || exit 1
        # Modules arrive while the worker that asked for them sleeps (runtime/embed/web/downloads.mjs).
        "$node" "$repo/tests/web/downloads.mjs" "$playwright" || exit 1
        # The cover of a page that is one program's own stays while the snapshot it goes on from comes.
        "$node" "$repo/tests/web/cover.mjs" "$playwright" || exit 1
        # The next visit starts with the machine code the browser made of them.
        "$node" "$repo/tests/web/code_cache.mjs" "$playwright" || exit 1
        # A fence is done when the GPU is, and says so (runtime/embed/web/gl.mjs, Fences).
        "$node" "$repo/tests/web/gl_fences.mjs" "$playwright" || exit 1
        # What the page keeps of a WebGL2 context's state (runtime/embed/web/gl_state.mjs) is what the
        # context has: random commands on both, three sequences.
        for seed in 1 2 3; do
            SEED=$seed "$node" "$repo/tests/web/gl_state.mjs" "$playwright" || exit 1
            # Buffers whose bytes are in the module's memory (runtime/embed/web/gl_buffers.mjs) paint what
            # buffers filled by hand do.
            SEED=$seed "$node" "$repo/tests/web/gl_buffers.mjs" "$playwright" || exit 1
            # What a snapshot reads of a texture (runtime/embed/web/gl_contents.mjs) is what was uploaded.
            SEED=$seed "$node" "$repo/tests/web/gl_contents.mjs" "$playwright" || exit 1
        done
        # The same of virglrenderer's resources, through the C that a snapshot calls (runtime/host/virgl/virgl_contents.h).
        ZIG=$zig NODE=$node sh "$repo/tests/gpu/web.sh" "$out/gpu" "$playwright" || exit 1
        ;;
    *) printf '%s\n' 'web: home, downloads, cover, code_cache, gl_fences, gl_state, gl_buffers, gl_contents, gpu: skipped: chromium not installed' ;;
esac

root=${VMIA_TEST_ROOTFS:-}
[ -n "$root" ] && [ -x "$root/bin/busybox" ] || skip 'no VMIA_TEST_ROOTFS with /bin/busybox'

# The shared sessions' endpoint (runtime/embed/web/cloudflare/snapshots.mjs) on its own, then in
# the page (page.mjs's Share link, through serve.mjs).
"$node" "$repo/tests/web/snapshots_unit.mjs" || exit 1
# The page's Worker (runtime/embed/web/cloudflare/site.mjs) with stand-ins for R2 and its bindings.
"$node" "$repo/tests/web/site_unit.mjs" || exit 1
# The page's mixer of the guest's sound (runtime/embed/web/mixer.mjs), on a clock of its own.
"$node" "$repo/tests/web/mixer_unit.mjs" || exit 1
# The desktop's layout (runtime/embed/web/desktop.mjs): the guest's screen, windows larger than the page.
"$node" "$repo/tests/web/desktop_unit.mjs" || exit 1
# What a person does on the desktop, in each browser, as the messages the guest's side gets (input.mjs).
"$node" "$repo/tests/web/input.mjs" "$playwright" || exit 1
# What the deploy's sync sends, deletes, and keeps for the shared sessions (sync_r2.py).
python3 "$repo/tests/web/sync_r2_unit.py" || exit 1

rm -rf "$out/root"
cp -a "$root" "$out/root"
mkdir -p "$out/root/usr/local/bin"
"$zig" cc -target x86_64-linux-musl -O1 -static -s "$repo/tests/web/wl_window.c" -o "$out/root/usr/local/bin/wl_window"
# The counter Save and Load carry between the page and the native vmia (tests/migrate/across.py's).
"$zig" cc -target x86_64-linux-musl -O1 -static -s "$repo/tests/matrix/counter.c" -o "$out/root/usr/local/bin/counter"
# The instance's screen's program (tests/android/screen.c): it paints /dev/fb0 and reads the touchscreen.
"$zig" cc -target x86_64-linux-musl -O1 -static -s "$repo/tests/android/screen.c" -o "$out/root/usr/local/bin/android-screen"
# A tone, for what the page plays (tests/web/sound.mjs).
"$zig" cc -target x86_64-linux-musl -O1 -static -s "$repo/tests/linux/sound.c" -o "$out/root/usr/local/bin/sound"
# Random virgl streams, for a snapshot in the middle of drawing (tests/gpu/web_restore.mjs).
"$zig" cc -target x86_64-linux-musl -O1 -static -s -I "$repo/runtime" "$repo/tests/gpu/guest_stream.c" -o "$out/root/usr/local/bin/guest_stream"
ZIG=$zig sh "$repo/runtime/tools/build_web.sh" "$out/root" "$out/site"
# The native vmia that restores what the page pushes back.
ZIG=$zig sh "$repo/runtime/tools/build_linux.sh" "$out/native" >"$out/native.log" 2>&1 ||
    { cat "$out/native.log" >&2; exit 1; }
rm -rf "$out/site/cos" "$out/save"
case ",$browsers," in
    *,chromium,*) "$node" "$repo/tests/web/sound.mjs" "$playwright" "$out/site" 'sound tone' 2 440 chromium || exit 1
        "$node" "$repo/tests/gpu/web_restore.mjs" "$playwright" "$out/site" 3 || exit 1 ;;
    *) printf '%s\n' 'web: sound, gpu restore: skipped: chromium not installed' ;;
esac
"$node" "$repo/tests/web/page.mjs" "$playwright" "$out/site" "$out" "$out/native/vmia"
