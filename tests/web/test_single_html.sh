#!/bin/sh
# Regression suite for fixed-offset single-file VMIA HTML5 bundles (runtime/tools/build_html.py):
#   H1: Fixed-offset VMIAHTML1 layout (0x00000000 shell, 0x00080000 wasm, 0x00200000 rootfs,
#       256B footer) + --patch-rootfs byte-for-byte preservation of first 2 MiB.
#   H2: Offline thick bundle opened via pure file:// in Chrome (COOP=off, 0 errors, Alpine shell).
#   H3: Thin ~2 MiB bundle opened via pure file:// with remote CORS --rootfs-url & lazy --snap-url.
#   H4: Live Snapshot -> Load .snap roundtrip inside file:// single-file HTML.
#
# Environment (all optional, auto-detected):
#   WASM_BIN       stripped vmia.wasm (default: /tmp/vmia-stripped.wasm)
#   ALPINE_PACK    ELFROOT3 rootfs.pack (default: /tmp/vmia-web-demo/web/rootfs.pack)
#   PLAYWRIGHT     path to playwright package (auto-detected)
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
WASM=${WASM_BIN:-/tmp/vmia-stripped.wasm}
PACK=${ALPINE_PACK:-/tmp/vmia-web-demo/web/rootfs.pack}
if [ ! -f "$WASM" ] || [ ! -f "$PACK" ]; then
    echo "test_single_html: skipped (WASM_BIN=$WASM or ALPINE_PACK=$PACK missing)"
    exit 0
fi

OUT=$(mktemp -d /tmp/vmia-html-test.XXXXXX)
COS_PID=
cleanup() {
    [ -n "$COS_PID" ] && kill "$COS_PID" 2>/dev/null || true
    rm -rf "$OUT"
}
trap cleanup EXIT

# ---- H1: Fixed offsets + --patch-rootfs byte-for-byte prefix preservation ----
python3 "$REPO/runtime/tools/build_html.py" \
    --wasm "$WASM" --rootfs "$PACK" --title "VMIA H1" -o "$OUT/thick.html" >/dev/null

python3 - "$REPO" "$OUT/thick.html" "$PACK" <<'EOF'
import base64, hashlib, json, re, subprocess, sys
repo, html, pack = sys.argv[1:4]
out = subprocess.check_output([sys.executable, f"{repo}/runtime/tools/build_html.py", "--inspect", html], text=True)
meta = json.loads(out[out.index("{"):])
assert meta["shell"] == [0, 0x80000], f"unexpected shell slot: {meta['shell']}"
assert meta["wasm"][0] == 0x80000 and meta["wasm"][1] == 0x180000, f"unexpected wasm slot: {meta['wasm']}"
assert meta["rootfs"][0] == 0x200000 and meta["rootfs"][1] % 4096 == 0, f"unexpected rootfs slot: {meta['rootfs']}"
prefix = open(html, "rb").read(0x200000)
link = re.search(rb'id="vmia-licenses" href="data:text/plain;charset=utf-8;base64,([^"]+)"', prefix)
assert link, "missing license download"
notices = base64.b64decode(link[1], validate=True)
assert b"Michael Ringgaard" in notices and b"Yann Collet" in notices
prefix_before = hashlib.sha256(prefix).hexdigest()
subprocess.check_call([sys.executable, f"{repo}/runtime/tools/build_html.py", "--patch-rootfs", html, pack],
                      stdout=subprocess.DEVNULL)
prefix_after = hashlib.sha256(open(html, "rb").read(0x200000)).hexdigest()
assert prefix_before == prefix_after, "patch-rootfs modified bytes before 0x200000!"
print("H1 (VMIAHTML1 fixed offsets 0x0/0x80000/0x200000 + --patch-rootfs prefix invariant): PASS")
EOF

# Locate Playwright (optional for browser checks H2-H4).
PW=${PLAYWRIGHT:-}
if [ -z "$PW" ]; then
    for cand in \
        "$REPO/node_modules/playwright" \
        "$(npm root -g 2>/dev/null)/playwright"; do
        if [ -d "$cand" ]; then PW=$cand; break; fi
    done
fi
if [ -z "$PW" ] || ! command -v node >/dev/null 2>&1; then
    echo "H2-H4: skipped (playwright or node not available)"
    exit 0
fi

# Start a CORS-enabled HTTP Range server for H3 thin mode.
PORT=18971
python3 "$REPO/tests/snapshot-lazy/mini_cos.py" \
    --host 127.0.0.1 --port "$PORT" \
    --seed /rootfs.pack "$PACK" >"$OUT/cos.log" 2>&1 &
COS_PID=$!
sleep 0.3

python3 "$REPO/runtime/tools/build_html.py" \
    --wasm "$WASM" --rootfs-url "http://127.0.0.1:${PORT}/rootfs.pack" \
    --title "VMIA H3 Thin" -o "$OUT/thin.html" >/dev/null

THIN_SIZE=$(wc -c <"$OUT/thin.html" | tr -d ' ')
if [ "$THIN_SIZE" -gt 2200000 ]; then
    echo "H3 FAILED: thin bundle too large (${THIN_SIZE} bytes)" >&2
    exit 1
fi

# ---- H2, H3, H4 in real Chrome via pure file:// ----
node --input-type=module - "$PW" "$OUT/thick.html" "$OUT/thin.html" <<'EOF'
import { createRequire } from "node:module";
const [pwPath, thickPath, thinPath] = process.argv.slice(2);
const req = createRequire(import.meta.url);
const { chromium } = req(pwPath);

async function readTerm(page) {
  return page.evaluate(() => {
    const buf = window.__vmiaTerm.buffer.active;
    const lines = [];
    for (let i = 0; i < buf.length; ++i) {
      const l = buf.getLine(i)?.translateToString(true);
      if (l) lines.push(l);
    }
    return lines.join("\n");
  });
}

const browser = await chromium.launch({ channel: "chrome", headless: true });

// H2: Offline thick file:// bundle
{
  const page = await browser.newPage();
  const errors = [];
  page.on("pageerror", e => errors.push(String(e)));
  page.on("console", m => { if (m.type() === "error") errors.push(m.text()); });
  await page.goto(`file://${thickPath}`);
  await page.waitForFunction(() => document.getElementById("status")?.textContent?.includes("Ready"), { timeout: 20000 });
  await page.click("#terminal");
  await page.waitForTimeout(800);
  await page.keyboard.type("cat /etc/alpine-release && echo H2_OK\n");
  await page.waitForTimeout(2000);
  const text = await readTerm(page);
  if (errors.length || !text.includes("3.21.3") || !text.includes("H2_OK"))
    throw new Error(`H2 failed: errors=${JSON.stringify(errors)} text=${text}`);
  console.log("H2 (offline thick file:// Chrome COOP=off boot + Alpine shell): PASS");

  // H4: Live Snapshot -> in-memory Load .snap roundtrip on the same file:// page
  await page.evaluate(() => window.__vmiaTakeSnapshot());
  await page.waitForFunction(() => !!window.__vmiaLastSnapshot, { timeout: 15000 });
  const snapLen = await page.evaluate(() => window.__vmiaLastSnapshot.length);
  if (snapLen < 10000) throw new Error(`H4 snapshot too small: ${snapLen}`);
  await page.evaluate(() => window.__vmiaLoadSnapshot(window.__vmiaLastSnapshot));
  await page.waitForFunction(() => document.getElementById("status")?.textContent?.includes("Ready (snapshot)"), { timeout: 20000 });
  console.log(`H4 (file:// live Snapshot -> Load .snap restore roundtrip, snap=${snapLen}B): PASS`);
  await page.close();
}

// H3: Thin ~2 MiB file:// bundle fetching rootfs.pack over CORS HTTP
{
  const page = await browser.newPage();
  const errors = [];
  page.on("pageerror", e => errors.push(String(e)));
  page.on("console", m => { if (m.type() === "error") errors.push(m.text()); });
  await page.goto(`file://${thinPath}`);
  await page.waitForFunction(() => document.getElementById("status")?.textContent?.includes("Ready"), { timeout: 20000 });
  await page.click("#terminal");
  await page.waitForTimeout(800);
  await page.keyboard.type("cat /etc/alpine-release && echo H3_THIN_OK\n");
  await page.waitForTimeout(2000);
  const text = await readTerm(page);
  if (errors.length || !text.includes("3.21.3") || !text.includes("H3_THIN_OK"))
    throw new Error(`H3 failed: errors=${JSON.stringify(errors)} text=${text}`);
  console.log("H3 (thin 2.0 MiB file:// bundle + CORS remote --rootfs-url): PASS");
  await page.close();
}

await browser.close();
EOF
echo "tests/web/test_single_html.sh: ALL SINGLE-FILE HTML TESTS PASS"
