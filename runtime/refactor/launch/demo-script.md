# Hero video: browser → Mac → browser in 30 seconds

The story: a Linux shell is counting in a browser tab. We snapshot it, and it carries on counting in a
native process on a Mac. Then it goes back to the browser. There is no VM, and no command needs root.

The guest is x86-64 Alpine, so the Mac side uses the **x86-64 (Rosetta) build** of VMIA. The capability
matrix marks WASM ↔ macOS Rosetta as verified (`moon run vmia:live-cross-migrate`; Node.js, and
in Chromium per `runtime/refactor/43-lazy-snapshot-cos.md` section 7). AArch64 WebAssembly ↔ macOS
is marked 🟡, so do not use it for the video.

## Status of each step (checked 2026-12-13 in a Linux x86-64 container, headless Chrome)

| Step | Result here |
| --- | --- |
| Page starts a login shell (`build_web.sh`, `serve.mjs`) | Works |
| **Browser → native: the "Push Back to Mac" button** | **Failed**: `vmia: snapshot failed (process may have exited or have uncheckpointable fds)`. Tried with a login shell running a loop, cross-origin isolated and not, with `?aot=off`, and on a page restored from a native snapshot. Node.js `vmia.snapshot()` of the same kind of shell (with a terminal, `run -t`) worked and restored on native Linux. The browser path (`snapshotAsync` from `runtime/embed/web/worker.mjs`) needs fixing or confirming on the maintainer's machine before recording |
| Native → browser: `?restore=/cos/NAME.snap` | Works from native Linux x86-64 if the source ran with `--cpu x86-64-v2`. Without it the page says `the host CPU lacks a feature the guest's CPU has: pclmulqdq` |
| Native Linux ↔ Node.js WebAssembly | Works both ways (`node runtime/embed/js/node.mjs ... --snapshot`, `--snapshot-out`) |
| Anything on macOS | Not run: needs a Mac |

So the full shot list below needs (1) the Push Back fix, and (2) a Mac to record on. Until then,
the fallback cut at the end can be recorded in a Linux container today.

## Setup (on the Mac, once)

Xcode command line tools, Zig 0.15.2, Node.js 22+ and Python 3.12+ are needed. Serve the page and the snapshot drop
directory (`/cos/`) from the Mac itself, so that the browser and the native process share one disk.

```sh
export ZIG=/path/to/zig
sh runtime/tools/build_macos_rosetta.sh /tmp/vmia-x64          # x86-64 vmia, runs under Rosetta
curl -fsSL -o /tmp/alpine.tar.gz \
  https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  /tmp/alpine.tar.gz" | shasum -a 256 -c -
VMIA_HOME=/tmp/demo-home /tmp/vmia-x64/vmia import /tmp/alpine.tar.gz
sh runtime/tools/build_web.sh /tmp/demo-home/images/default/rootfs /tmp/web   # vmia.wasm, rootfs.pack, page
mkdir -p /tmp/cos
node runtime/embed/web/serve.mjs /tmp/web --cos /tmp/cos       # http://127.0.0.1:8080/
```

The native side must restore against **the same `rootfs.pack` the page used**: `/tmp/web/rootfs.pack`.

Screen layout: a browser window on the left and a Terminal on the right, both visible all the time.
Use large fonts (Terminal at 20 pt or more) and a dark theme on both.

## Shot list

| Time | Screen | Action (exact) | Caption |
| --- | --- | --- | --- |
| 0–4 s | Browser | Open `http://127.0.0.1:8080/`. The status bar reads "Alpine Linux in vmia.wasm"; a `vmia:~#` prompt appears | Linux shell in a browser tab |
| 4–9 s | Browser | Paste and press Enter: `i=0; while :; do i=$((i+1)); [ $((i % 20000)) = 0 ] && echo tick $i; done` | It is counting |
| 9–12 s | Browser | Click **Push Back to Mac**. The status reads `Pushed snapshot (… KiB) -> /cos/from-web.snap` | Snapshot the running process |
| 12–19 s | Terminal | `/tmp/vmia-x64/vmia restore --name demo --root /tmp/web/rootfs.pack /tmp/cos/from-web.snap`; ticks continue from the browser's last number | Same process, now native on macOS. No VM, no root |
| 19–23 s | Second Terminal tab | `/tmp/vmia-x64/vmia snapshot --exit demo /tmp/cos/from-mac.snap` | Snapshot it again |
| 23–28 s | Browser | Open `http://127.0.0.1:8080/?restore=/cos/from-mac.snap`. The status reads `Live migrated from /cos/from-mac.snap`; ticks continue | And back to the browser |
| 28–30 s | End card | `github.com/beordle/vmia`. Below it, in small type: "Alpha. Not a security sandbox." | |

Checks before recording, none of which has been run:

- Push Back must produce `/tmp/cos/from-web.snap` (see the failure above).
- The snapshot holds a login shell with a terminal. The restored process in the Terminal should draw
  on the Terminal's console. In the Linux container, a Node.js `run -t` snapshot restored this way on native Linux
  and kept counting. Note that an interactive shell ignores SIGTERM, so stop it with `vmia stop demo`.
- The browser's default CPU must be one that Rosetta's x86-64 provides. Before the shoot, check that the
  restore does not report a missing CPU feature.
- `vmia snapshot` on the Mac of a process restored from the browser: AGENTS.md lists "a pseudo-terminal of its own" among
  the reasons for refusing a snapshot, while the matrix lists PTY migration as working. If it refuses,
  restart the counter in the page without a terminal, or shoot the fallback cut.
- `?restore=` mode uses pipes, not a terminal. The page echoes typed lines itself. That is fine for the
  counter, but do not type into the page in the last shot.

## Fallback cut (recordable in a Linux container today)

This cut shows only native → browser. All commands are from the README and were run on 2026-12-13.

| Time | Screen | Action |
| --- | --- | --- |
| 0–8 s | Terminal | `dist/native/vmia run --name counter --cpu x86-64-v2 --root /tmp/web/rootfs.pack /bin/sh -c 'i=0; while :; do i=$((i+1)); [ $((i % 100000)) = 0 ] && echo tick $i; done'` |
| 8–12 s | Second terminal | `dist/native/vmia snapshot --exit counter /tmp/cos/linux.snap` |
| 12–24 s | Browser | `http://127.0.0.1:8080/?restore=/cos/linux.snap`. In our run, the status read `Live migrated from /cos/linux.snap (1156 KiB, 0 Range reqs, 794ms)`, and the count went on from `tick 700000` to `tick 800000` |
| 24–30 s | End card | As above |

To record the browser in a container, use Playwright with `recordVideo` on a page
of 900 × 500 or larger, and use any screen recorder for the terminal. Compose the two side by side
afterwards. The terminal part can be recorded with `asciinema` and rendered with `agg`. These tools are not
part of the repository.

## Do not

- Do not show the Mac running an AArch64 guest and the browser running an x86-64 guest in the same story
  as if one process moved between them.
- Do not caption anything with "secure" or "sandboxed".
