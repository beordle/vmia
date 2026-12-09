#!/usr/bin/env python3
"""Pack VMIA (vmia.wasm + rootfs.pack + optional snapshot) into a single,
offline-runnable, fixed-offset HTML5 file (VMIAHTML1).

Works both when double-clicked locally via file:// (zero fetch, zero data://,
zero COOP/COEP required) and when hosted over HTTPS.

Fixed-offset binary layout (4 KiB page-aligned slots):
  0x00000000 .. 0x00080000  (512 KiB)  HTML5 + CSS + xterm.js + vmia.mjs + bootstrap
  0x00080000 .. 0x00200000  (1.5 MiB)  <script id="vmia-wasm">   gzip+base64(vmia.wasm)
  0x00200000 .. <aligned>   (4K align) <script id="vmia-rootfs"> gzip+base64(rootfs.pack)
  <aligned>  .. <aligned>   (optional) <script id="vmia-snap">   gzip+base64(snapshot)
  EOF - 256  .. EOF         (256 B)    <!-- VMIAHTML1 {json directory} -->

Usage:
  python3 runtime/tools/build_html.py --wasm vmia.wasm --rootfs rootfs.pack -o vmia.html
  python3 runtime/tools/build_html.py --inspect vmia.html
  python3 runtime/tools/build_html.py --patch-rootfs vmia.html new_rootfs.pack
"""

import argparse
import base64
import gzip
import hashlib
import json
import os
import re
import sys
from pathlib import Path

PAGE = 4096
SHELL_OFFSET = 0x00000000
WASM_OFFSET = 0x00080000   # 512 KiB
ROOTFS_OFFSET = 0x00200000 # 2.0 MiB
FOOTER_SIZE = 256


def align_up(n: int, step: int = PAGE) -> int:
    return (n + step - 1) // step * step


def pad_html_comment(data: bytes, target_size: int) -> bytes:
    if len(data) > target_size:
        raise ValueError(f"section size {len(data)} exceeds fixed slot {target_size}")
    gap = target_size - len(data)
    if gap == 0:
        return data
    if gap < 8:
        return data + b"\n" * gap
    return data + b"<!--" + b" " * (gap - 8) + b"-->\n"


def encode_slot(tag_id: str, raw: bytes) -> tuple[bytes, int, str]:
    gz = gzip.compress(raw, compresslevel=9, mtime=0)
    b64 = base64.b64encode(gz)
    sha = hashlib.sha256(raw).hexdigest()[:16]
    block = (
        f'<script type="text/plain" id="{tag_id}" data-encoding="gzip+base64" '
        f'data-raw="{len(raw)}" data-sha256="{sha}">\n'
    ).encode("ascii") + b64 + b"\n</script>\n"
    return block, len(gz), sha


def strip_es_module_syntax(src: str) -> str:
    # Remove single-line `import ... from '...';`, line-start `export { ... };`, leading `export `
    # keywords, and `import.meta.url` so net.mjs + vmia.mjs run as classic JS in Blob Worker or main thread.
    src = re.sub(r"(?m)^import\s+\{[^}]*\}\s+from\s+['\"][^'\"]+['\"];?\s*$", "", src)
    src = re.sub(r"(?m)^export\s+(?=(?:async\s+)?(?:function|class|const|let|var)\b)", "", src)
    src = re.sub(r"(?m)^export\s*\{[^}]*\}\s*;?\s*$", "", src)
    src = src.replace("import.meta.url", "(globalThis.location?.href || 'http://localhost/')")
    return src


def build_worker_source(runtime: Path) -> str:
    wisp_proto_js = strip_es_module_syntax((runtime / "embed/wisp/protocol.mjs").read_text("utf-8"))
    wisp_client_js = strip_es_module_syntax((runtime / "embed/wisp/client.mjs").read_text("utf-8"))
    net_js = strip_es_module_syntax((runtime / "embed/js/net.mjs").read_text("utf-8"))
    vmia_js = strip_es_module_syntax((runtime / "embed/js/vmia.mjs").read_text("utf-8"))
    runner = r"""
// Inline Blob Worker entry for VMIAHTML1 single-file distribution.
let vmia = null;
const enc = new TextEncoder();

self.onmessage = async ({ data }) => {
  if (data.type === 'input') { vmia?.input(data.bytes); return; }
  if (data.type === 'resize') { vmia?.resize(data.cols, data.rows); return; }
  if (data.type === 'snapshot') {
    const snap = vmia?.snapshot();
    if (snap) self.postMessage({ type: 'snapshot', bytes: snap }, [snap.buffer]);
    else self.postMessage({ type: 'status', text: 'Snapshot unavailable right now', failed: true });
    return;
  }
  if (data.type !== 'start') return;
  try {
    const t0 = performance.now();
    self.postMessage({ type: 'status', text: 'Compiling vmia.wasm...' });
    const mod = await WebAssembly.compile(data.wasmBytes);
    const wisp = data.wisp || '';
    const network = wisp ? new WispNetwork() : undefined;
    vmia = await Vmia.load(mod, {
      stdout: bytes => self.postMessage({ type: 'output', bytes }),
      stderr: bytes => self.postMessage({ type: 'output', bytes }),
      network,
    });
    vmia.image('alpine', new Uint8Array(data.rootfsBytes));
    const dt = Math.round(performance.now() - t0);
    const netTag = wisp ? `, net=${wisp}` : ', offline';
    if (data.snapBytes) {
      const snap = new Uint8Array(data.snapBytes);
      vmia.snapshotSource(snap.length, (off, len, dst) => {
        const o = Number(off);
        dst.set(snap.subarray(o, o + len));
        return 0;
      });
      self.postMessage({ type: 'ready', text: `Restored embedded snapshot in ${dt} ms (Blob Worker${netTag})` });
      const args = ['restore', '--lazy', '--root', 'alpine', '--remap', '/tmp'];
      if (wisp) args.push('--egress', wisp);
      args.push('/snap');
      const code = await vmia.run(args, { stdin: true });
      self.postMessage({ type: 'exit', code });
    } else {
      const cmd = data.cmd && data.cmd.length ? data.cmd : ['/bin/sh', '-l'];
      self.postMessage({ type: 'ready', text: `Ready in ${dt} ms (Blob Worker, COOP=${self.crossOriginIsolated ? 'on' : 'off'}${netTag})` });
      const args = ['run', '-w', '/root'];
      if (wisp) args.push('--egress', wisp);
      args.push('alpine', ...cmd);
      const code = await vmia.run(args, {
        terminal: { cols: data.cols || 80, rows: data.rows || 24 },
      });
      self.postMessage({ type: 'exit', code });
    }
  } catch (err) {
    self.postMessage({ type: 'status', text: `Error: ${err?.message || err}`, failed: true });
  }
};
"""
    return (
        f"const {{ WispNetwork }} = (() => {{\n{wisp_proto_js}\n{wisp_client_js}\nreturn {{ WispNetwork }};\n}})();\n"
        f"const {{ netImports }} = (() => {{\n{net_js}\nreturn {{ netImports }};\n}})();\n"
        f"{vmia_js}\n{runner}"
    )


def wrap_es_module_global(src: str) -> str:
    """Wrap a zero-import minified ES module (xterm.mjs / addon-fit.mjs) in an IIFE
    that exposes its `export{local as Public}` bindings on globalThis without polluting globals."""
    def repl(m: re.Match) -> str:
        assigns = []
        for item in m.group(1).split(","):
            item = item.strip()
            if not item:
                continue
            parts = re.split(r"\s+as\s+", item)
            local_name = parts[0].strip()
            public_name = parts[1].strip() if len(parts) > 1 else local_name
            assigns.append(f"globalThis.{public_name}={local_name};")
        return "".join(assigns)
    src = re.sub(r"\bexport\s*\{([^}]*)\}\s*;?", repl, src)
    src = re.sub(r"//[#@]\s*sourceMappingURL=.*$", "", src, flags=re.M)
    return f"(()=>{{{src}\n}})();"


def build_shell_html(runtime: Path, title: str, default_cmd: list[str], default_wisp: str = "") -> bytes:
    xterm_css = (runtime / "third_party/xterm/xterm.css").read_text("utf-8")
    xterm_js = wrap_es_module_global((runtime / "third_party/xterm/xterm.mjs").read_text("utf-8"))
    fit_js = wrap_es_module_global((runtime / "third_party/xterm/addon-fit.mjs").read_text("utf-8"))
    worker_js = build_worker_source(runtime)
    # Escape </script> inside inline JS payloads so HTML parser never terminates early.
    safe_worker_json = json.dumps(worker_js).replace("</", "<\\/")
    safe_cmd_json = json.dumps(default_cmd)
    safe_wisp_json = json.dumps(default_wisp)

    html = f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>{title}</title>
<style>
{xterm_css}
html,body{{margin:0;height:100%;background:#101010;color:#d4d4d4;font:13px/1.4 ui-monospace,Menlo,Consolas,monospace;display:flex;flex-direction:column}}
#bar{{display:flex;align-items:center;gap:10px;padding:6px 12px;background:#1b1b1b;border-bottom:1px solid #2d2d2d;flex:0 0 auto}}
#title{{font-weight:600;color:#fff}}
#status{{flex:1;color:#9cdcfe;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}}
#status.failed{{color:#f48771}}
button{{background:#2d2d2d;color:#e0e0e0;border:1px solid #444;border-radius:4px;padding:3px 10px;cursor:pointer;font:inherit}}
button:hover{{background:#3c3c3c}}
#terminal{{flex:1;min-height:0;padding:4px}}
</style>
</head>
<body>
<div id="bar">
  <span id="title">{title}</span>
  <span id="status">Booting VMIA single-file HTML...</span>
  <button id="snapBtn" title="Save live process memory snapshot (.snap)">Snapshot</button>
</div>
<div id="terminal"></div>
<script>
{xterm_js}
{fit_js}
</script>
<script>
(() => {{
  const WORKER_SRC = {safe_worker_json};
  const DEFAULT_CMD = {safe_cmd_json};
  const DEFAULT_WISP = {safe_wisp_json};
  const query = new URLSearchParams(location.search);
  const wispUrl = query.get('wisp') === 'off' ? '' : (query.get('wisp') || DEFAULT_WISP);
  const statusEl = document.getElementById('status');
  const snapBtn = document.getElementById('snapBtn');
  const say = (text, failed = false) => {{
    statusEl.textContent = text;
    statusEl.classList.toggle('failed', failed);
  }};

  const term = new Terminal({{
    cursorBlink: true,
    fontFamily: 'ui-monospace, Menlo, Consolas, "DejaVu Sans Mono", monospace',
    fontSize: 14,
    scrollback: 5000,
    theme: {{ background: '#101010' }},
  }});
  const fit = new FitAddon();
  term.loadAddon(fit);
  term.open(document.getElementById('terminal'));
  fit.fit();
  window.__vmiaTerm = term;
  window.__vmiaStatus = () => statusEl.textContent;

  async function decodeSlot(id) {{
    const el = document.getElementById(id);
    if (!el) return null;
    const b64 = el.textContent.replace(/\\s+/g, '');
    if (!b64) return null;
    const bin = atob(b64);
    const gz = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; ++i) gz[i] = bin.charCodeAt(i);
    if (el.dataset.encoding === 'gzip+base64') {{
      const ds = new DecompressionStream('gzip');
      const stream = new Blob([gz]).stream().pipeThrough(ds);
      return new Uint8Array(await new Response(stream).arrayBuffer());
    }}
    return gz;
  }}

  async function boot() {{
    const t0 = performance.now();
    say('Decoding embedded vmia.wasm & rootfs.pack...');
    const [wasmBytes, rootfsBytes, snapBytes] = await Promise.all([
      decodeSlot('vmia-wasm'),
      decodeSlot('vmia-rootfs'),
      decodeSlot('vmia-snap'),
    ]);
    if (!wasmBytes || !rootfsBytes) throw new Error('missing embedded vmia-wasm or vmia-rootfs slot');

    const enc = new TextEncoder();
    let worker = null;
    try {{
      const blob = new Blob([WORKER_SRC], {{ type: 'text/javascript' }});
      worker = new Worker(URL.createObjectURL(blob));
    }} catch (e) {{
      worker = null;
    }}

    if (worker) {{
      term.onData(text => worker.postMessage({{ type: 'input', bytes: enc.encode(text) }}));
      term.onBinary(text => worker.postMessage({{ type: 'input', bytes: Uint8Array.from(text, c => c.charCodeAt(0)) }}));
      term.onResize(({{ cols, rows }}) => worker.postMessage({{ type: 'resize', cols, rows }}));
      new ResizeObserver(() => fit.fit()).observe(document.getElementById('terminal'));
      snapBtn.onclick = () => worker.postMessage({{ type: 'snapshot' }});
      worker.onmessage = ({{ data }}) => {{
        if (data.type === 'output') term.write(data.bytes);
        else if (data.type === 'status' || data.type === 'ready') say(data.text, !!data.failed);
        else if (data.type === 'exit') say(`Guest exited (${{data.code}})`);
        else if (data.type === 'snapshot') {{
          const a = document.createElement('a');
          a.href = URL.createObjectURL(new Blob([data.bytes], {{ type: 'application/octet-stream' }}));
          a.download = 'vmia.snap';
          a.click();
          say(`Saved vmia.snap (${{data.bytes.length}} bytes)`);
        }}
      }};
      const transfers = [wasmBytes.buffer, rootfsBytes.buffer];
      if (snapBytes) transfers.push(snapBytes.buffer);
      worker.postMessage({{
        type: 'start',
        wasmBytes: wasmBytes.buffer,
        rootfsBytes: rootfsBytes.buffer,
        snapBytes: snapBytes ? snapBytes.buffer : null,
        cmd: DEFAULT_CMD,
        wisp: wispUrl,
        cols: term.cols,
        rows: term.rows,
      }}, transfers);
      return;
    }}

    // Fallback when a browser blocks Blob Worker under file://: run cooperatively on main thread.
    say('Blob Worker blocked; running cooperatively on main thread...');
    const fn = new Function(WORKER_SRC.replace(/self\\.onmessage[\\s\\S]*$/, 'return {{ Vmia, WispNetwork }};'));
    const {{ Vmia, WispNetwork }} = fn();
    const mod = await WebAssembly.compile(wasmBytes);
    const vmia = await Vmia.load(mod, {{
      stdout: b => term.write(b),
      stderr: b => term.write(b),
      network: wispUrl ? new WispNetwork() : undefined,
    }});
    vmia.image('alpine', rootfsBytes);
    term.onData(text => vmia.input(enc.encode(text)));
    term.onResize(({{ cols, rows }}) => vmia.resize(cols, rows));
    new ResizeObserver(() => fit.fit()).observe(document.getElementById('terminal'));
    snapBtn.onclick = () => {{
      const snap = vmia.snapshot();
      if (!snap) {{ say('Snapshot unavailable', true); return; }}
      const a = document.createElement('a');
      a.href = URL.createObjectURL(new Blob([snap], {{ type: 'application/octet-stream' }}));
      a.download = 'vmia.snap';
      a.click();
      say(`Saved vmia.snap (${{snap.length}} bytes)`);
    }};
    const dt = Math.round(performance.now() - t0);
    say(`Ready in ${{dt}} ms (Main Thread fallback, COOP=${{crossOriginIsolated ? 'on' : 'off'}}${{wispUrl ? ', net=' + wispUrl : ', offline'}})`);
    const runArgs = ['run', '-w', '/root'];
    if (wispUrl) runArgs.push('--egress', wispUrl);
    runArgs.push('alpine', ...DEFAULT_CMD);
    const code = await vmia.run(runArgs, {{
      terminal: {{ cols: term.cols, rows: term.rows }},
    }});
    say(`Guest exited (${{code}})`);
  }}

  window.addEventListener('DOMContentLoaded', () => {{
    boot().catch(err => say(`Boot failed: ${{err?.message || err}}`, true));
  }});
}})();
</script>
</body>
</html>
"""
    return html.encode("utf-8")


def build_footer(meta: dict) -> bytes:
    body = ("<!-- VMIAHTML1 " + json.dumps(meta, separators=(",", ":"))).encode("ascii")
    suffix = b" -->\n"
    if len(body) + len(suffix) > FOOTER_SIZE:
        raise ValueError(f"VMIAHTML1 footer too large ({len(body) + len(suffix)} > {FOOTER_SIZE})")
    return body + b" " * (FOOTER_SIZE - len(body) - len(suffix)) + suffix


def parse_footer(path: Path) -> dict:
    with path.open("rb") as f:
        f.seek(-FOOTER_SIZE, os.SEEK_END)
        raw = f.read(FOOTER_SIZE).decode("ascii", errors="strict")
    m = re.match(r"^<!-- VMIAHTML1 (\{.*\})\s*-->\n?$", raw)
    if not m:
        raise ValueError(f"{path}: missing VMIAHTML1 footer")
    return json.loads(m.group(1))


def cmd_build(args: argparse.Namespace) -> None:
    runtime = Path(__file__).resolve().parent.parent
    shell_raw = build_shell_html(runtime, args.title, args.cmd.split(), args.wisp or "")
    wasm_raw = Path(args.wasm).read_bytes()
    rootfs_raw = Path(args.rootfs).read_bytes()
    snap_raw = Path(args.snapshot).read_bytes() if args.snapshot else None

    # Fixed slot 0: HTML+JS+xterm shell [0x00000000, WASM_OFFSET)
    wasm_off = max(WASM_OFFSET, align_up(len(shell_raw), PAGE))
    shell_slot = pad_html_comment(shell_raw, wasm_off)

    # Fixed slot 1: vmia.wasm [wasm_off, rootfs_off)
    wasm_block, wasm_gz, wasm_sha = encode_slot("vmia-wasm", wasm_raw)
    rootfs_off = max(ROOTFS_OFFSET, align_up(wasm_off + len(wasm_block), PAGE))
    wasm_slot = pad_html_comment(wasm_block, rootfs_off - wasm_off)

    # Fixed slot 2: rootfs.pack [rootfs_off, snap_off) (4 KiB aligned)
    rootfs_block, rootfs_gz, rootfs_sha = encode_slot("vmia-rootfs", rootfs_raw)
    rootfs_slot_len = align_up(len(rootfs_block), PAGE)
    rootfs_slot = pad_html_comment(rootfs_block, rootfs_slot_len)
    snap_off = rootfs_off + rootfs_slot_len

    # Optional slot 3: snapshot.snap [snap_off, footer_off) (4 KiB aligned)
    snap_slot = b""
    snap_meta = None
    if snap_raw is not None:
        snap_block, snap_gz, snap_sha = encode_slot("vmia-snap", snap_raw)
        snap_slot_len = align_up(len(snap_block), PAGE)
        snap_slot = pad_html_comment(snap_block, snap_slot_len)
        snap_meta = [snap_off, snap_slot_len, len(snap_raw), snap_sha]

    meta = {
        "v": 1,
        "shell": [SHELL_OFFSET, wasm_off],
        "wasm": [wasm_off, rootfs_off - wasm_off, len(wasm_raw), wasm_sha],
        "rootfs": [rootfs_off, rootfs_slot_len, len(rootfs_raw), rootfs_sha],
    }
    if snap_meta:
        meta["snap"] = snap_meta
    footer = build_footer(meta)

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(shell_slot)
        f.write(wasm_slot)
        f.write(rootfs_slot)
        f.write(snap_slot)
        f.write(footer)

    total = out_path.stat().st_size
    print(f"build_html: wrote {out_path} ({total / 1048576:.2f} MiB)")
    print(f"  shell : 0x{SHELL_OFFSET:08x} .. 0x{wasm_off:08x} ({len(shell_raw)} B raw / {wasm_off // 1024} KiB fixed)")
    print(f"  wasm  : 0x{wasm_off:08x} .. 0x{rootfs_off:08x} ({wasm_gz // 1024} KiB gz / {(rootfs_off - wasm_off) // 1024} KiB fixed)")
    print(f"  rootfs: 0x{rootfs_off:08x} .. 0x{snap_off:08x} ({rootfs_gz // 1024} KiB gz / {rootfs_slot_len // 1024} KiB aligned)")
    if snap_meta:
        print(f"  snap  : 0x{snap_off:08x} .. 0x{snap_off + len(snap_slot):08x} ({len(snap_raw) // 1024} KiB raw)")
    print(f"  footer: 0x{total - FOOTER_SIZE:08x} .. 0x{total:08x} ({FOOTER_SIZE} B VMIAHTML1)")


def cmd_inspect(path: Path) -> None:
    meta = parse_footer(path)
    print(f"{path} ({path.stat().st_size} bytes):")
    print(json.dumps(meta, indent=2))


def cmd_patch_rootfs(html_path: Path, new_rootfs_path: Path) -> None:
    meta = parse_footer(html_path)
    rootfs_off = meta["rootfs"][0]
    new_raw = new_rootfs_path.read_bytes()
    new_block, _, new_sha = encode_slot("vmia-rootfs", new_raw)
    new_slot_len = align_up(len(new_block), PAGE)
    new_slot = pad_html_comment(new_block, new_slot_len)

    prefix = html_path.read_bytes()[:rootfs_off]
    meta["rootfs"] = [rootfs_off, new_slot_len, len(new_raw), new_sha]
    meta.pop("snap", None)
    footer = build_footer(meta)
    with html_path.open("wb") as f:
        f.write(prefix)
        f.write(new_slot)
        f.write(footer)
    print(f"patched rootfs in-place at fixed offset 0x{rootfs_off:08x} ({new_slot_len // 1024} KiB); shell & wasm untouched")


def main() -> None:
    ap = argparse.ArgumentParser(description="Build fixed-offset single-file VMIA HTML5 bundle (VMIAHTML1)")
    ap.add_argument("--wasm", help="path to stripped vmia.wasm")
    ap.add_argument("--rootfs", help="path to ELFROOT3 rootfs.pack")
    ap.add_argument("--snapshot", help="optional embedded VMIASNAP snapshot")
    ap.add_argument("--cmd", default="/bin/sh -l", help="default guest command (default: '/bin/sh -l')")
    ap.add_argument("--wisp", default="", help="default Wisp WebSocket relay URL (ws:// or wss://) for guest networking")
    ap.add_argument("--title", default="VMIA Linux (Single-File HTML)", help="HTML page title")
    ap.add_argument("-o", "--output", help="output .html file")
    ap.add_argument("--inspect", help="inspect fixed-offset VMIAHTML1 layout of an .html file")
    ap.add_argument("--patch-rootfs", nargs=2, metavar=("HTML", "NEW_PACK"),
                    help="replace rootfs slot in-place at its fixed offset without touching shell/wasm")
    args = ap.parse_args()

    if args.inspect:
        cmd_inspect(Path(args.inspect))
    elif args.patch_rootfs:
        cmd_patch_rootfs(Path(args.patch_rootfs[0]), Path(args.patch_rootfs[1]))
    else:
        if not args.wasm or not args.rootfs or not args.output:
            ap.error("--wasm, --rootfs, and -o/--output are required")
        cmd_build(args)


if __name__ == "__main__":
    main()
