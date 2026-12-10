#!/usr/bin/env python3
"""Pack VMIA (vmia.wasm + rootfs.pack + optional snapshot) into a single,
offline-runnable, fixed-offset HTML5 file (VMIAHTML1).

Supports two packaging modes sharing the same fixed-offset layout:
  1. Offline thick bundle (~6.5 MiB): embeds vmia.wasm + rootfs.pack (+ optional snapshot).
     Double-click via file:// in Chrome/Safari with zero server and zero COOP/COEP.
  2. Thin COS/R2 bundle (~2.0 MiB): embeds shell + vmia.wasm only, and fetches rootfs.pack
     and/or lazy-restores .snap over CORS HTTP Range (--rootfs-url / --snap-url).

Fixed-offset binary layout (4 KiB page-aligned slots):
  0x00000000 .. 0x00080000  (512 KiB)  HTML5 + CSS + xterm.js + vmia.mjs + Wisp + bootstrap
  0x00080000 .. 0x00200000  (1.5 MiB)  <script id="vmia-wasm">   gzip+base64(vmia.wasm)
  0x00200000 .. <aligned>   (optional) <script id="vmia-rootfs"> gzip+base64(rootfs.pack)
  <aligned>  .. <aligned>   (optional) <script id="vmia-snap">   gzip+base64(snapshot)
  EOF - 256  .. EOF         (256 B)    <!-- VMIAHTML1 {json directory} -->

Usage:
  python3 runtime/tools/build_html.py --wasm vmia.wasm --rootfs rootfs.pack -o vmia.html
  python3 runtime/tools/build_html.py --wasm vmia.wasm --rootfs-url https://.../rootfs.pack -o thin.html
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
    # keywords, and `import.meta.url` so modules run as classic JS in Blob Worker or main thread.
    src = re.sub(r"(?m)^import\s+\{[^}]*\}\s+from\s+['\"][^'\"]+['\"];?\s*$", "", src)
    src = re.sub(r"(?m)^export\s+(?=(?:async\s+)?(?:function|class|const|let|var)\b)", "", src)
    src = re.sub(r"(?m)^export\s*\{[^}]*\}\s*;?\s*$", "", src)
    src = src.replace("import.meta.url", "(globalThis.location?.href || 'http://localhost/')")
    return src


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


def build_worker_source(runtime: Path) -> str:
    wisp_proto_js = strip_es_module_syntax((runtime / "embed/wisp/protocol.mjs").read_text("utf-8"))
    wisp_client_js = strip_es_module_syntax((runtime / "embed/wisp/client.mjs").read_text("utf-8"))
    keys_js = strip_es_module_syntax((runtime / "embed/web/keys.mjs").read_text("utf-8"))
    screen_js = strip_es_module_syntax((runtime / "embed/web/screen.mjs").read_text("utf-8"))
    desktop_js = strip_es_module_syntax((runtime / "embed/web/desktop.mjs").read_text("utf-8"))
    net_js = strip_es_module_syntax((runtime / "embed/js/net.mjs").read_text("utf-8"))
    vmia_js = strip_es_module_syntax((runtime / "embed/js/vmia.mjs").read_text("utf-8"))
    runner = r"""
// Inline Blob Worker entry for VMIAHTML1 single-file distribution.
let vmia = null;
let desktop = null;

async function fetchHttpRange(url, off, len) {
  const end = off + len - 1;
  const r = await fetch(url, { headers: { Range: `bytes=${off}-${end}` } });
  if (!r.ok && r.status !== 206) throw new Error(`HTTP ${r.status} fetching ${url}`);
  return new Uint8Array(await r.arrayBuffer());
}

async function headHttpSize(url) {
  const r = await fetch(url, { method: 'HEAD' });
  if (!r.ok) throw new Error(`HEAD ${r.status} for ${url}`);
  const len = Number(r.headers.get('content-length') || 0);
  const etag = r.headers.get('etag') || '';
  if (!len) throw new Error(`missing Content-Length for ${url}`);
  return { size: len, etag };
}

function makeSyncRangeReader(url, totalSize, blockBytes = 4194304, maxBlocks = 128) {
  const cache = new Map();
  const fetchBlock = (idx) => {
    if (cache.has(idx)) {
      const hit = cache.get(idx);
      cache.delete(idx);
      cache.set(idx, hit);
      return hit;
    }
    const start = idx * blockBytes;
    const end = Math.min(totalSize - 1, start + blockBytes - 1);
    const xhr = new XMLHttpRequest();
    xhr.open('GET', url, false);
    xhr.responseType = 'arraybuffer';
    xhr.setRequestHeader('Range', `bytes=${start}-${end}`);
    xhr.send(null);
    if (xhr.status !== 206 && xhr.status !== 200) throw new Error(`Range HTTP ${xhr.status} for ${url}`);
    let buf = new Uint8Array(xhr.response);
    if (xhr.status === 200 && buf.length > end - start + 1) buf = buf.subarray(start, end + 1);
    if (cache.size >= maxBlocks) cache.delete(cache.keys().next().value);
    cache.set(idx, buf);
    return buf;
  };
  return (offset, length, dst) => {
    let pos = Number(offset);
    let rem = length;
    let outOff = 0;
    while (rem > 0) {
      const idx = Math.floor(pos / blockBytes);
      const inBlk = pos - idx * blockBytes;
      const blk = fetchBlock(idx);
      const take = Math.min(rem, blk.length - inBlk);
      if (take <= 0) return -5;
      dst.set(blk.subarray(inBlk, inBlk + take), outOff);
      pos += take;
      outOff += take;
      rem -= take;
    }
    return 0;
  };
}

self.onmessage = async ({ data }) => {
  if (data.type === 'input') { vmia?.input(data.bytes); return; }
  if (data.type === 'stdin') { vmia?.stdin(data.bytes); return; }
  if (data.type === 'resize') { vmia?.resize(data.cols, data.rows); return; }
  if (data.type === 'pointer' || data.type === 'leave' || data.type === 'button' ||
      data.type === 'wheel' || data.type === 'key' || data.type === 'screen') {
    desktop?.input(data);
    if (data.type === 'screen') vmia?.screen(data.width, data.height);
    return;
  }
  if (data.type === 'drop_file') {
    const raw = data.bytes instanceof Uint8Array ? data.bytes : new Uint8Array(data.bytes);
    const safeName = String(data.name || 'dropped.bin').replace(/[^A-Za-z0-9._-]/g, '_');
    const rc = vmia?.writeTmpFile(safeName, raw, 0o755);
    if (rc !== 0) {
      self.postMessage({ type: 'status', text: `Drop failed (${rc}): /tmp/${safeName}`, failed: true });
      return;
    }
    const isElf = raw.length >= 4 && raw[0] === 0x7f && raw[1] === 0x45 && raw[2] === 0x4c && raw[3] === 0x46;
    const isExe = raw.length >= 2 && raw[0] === 0x4d && raw[1] === 0x5a;
    const isScript = raw.length >= 2 && raw[0] === 0x23 && raw[1] === 0x21;
    const kind = isElf ? 'elf' : isExe ? 'exe' : isScript ? 'script' : 'file';
    self.postMessage({ type: 'dropped', path: `/tmp/${safeName}`, name: safeName, kind, size: raw.length });
    if (data.run !== false) {
      let cmd = '';
      if (isElf || isScript) {
        cmd = `/tmp/${safeName}\n`;
      } else if (isExe) {
        cmd = `[ -e /proc/sys/fs/binfmt_misc/DOSWin ] || echo ':DOSWin:M::MZ::/usr/bin/wine:' > /proc/sys/fs/binfmt_misc/register 2>/dev/null; if [ -x /usr/bin/wine ]; then /tmp/${safeName}; else echo "[EXE detected: /tmp/${safeName} (${raw.length} bytes)] binfmt_misc -> /usr/bin/wine (Wine not installed in this image)"; fi\n`;
      } else {
        cmd = `ls -lh /tmp/${safeName}\n`;
      }
      vmia?.input(new TextEncoder().encode(cmd));
    }
    return;
  }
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

    let rootfsBytes = data.rootfsBytes ? new Uint8Array(data.rootfsBytes) : null;
    let lazyRootfsSize = 0;
    if (!rootfsBytes && data.rootfsUrl) {
      self.postMessage({ type: 'status', text: `Probing lazy rootfs ${data.rootfsUrl}...` });
      const info = await headHttpSize(data.rootfsUrl);
      lazyRootfsSize = info.size;
    }
    if (!rootfsBytes && !lazyRootfsSize) throw new Error('no embedded rootfs or --rootfs-url provided');

    const wisp = data.wisp || '';
    const network = wisp ? new WispNetwork() : undefined;
    let screen = null;
    if (data.gui && data.canvas) {
      screen = await createScreen(data.canvas, data.prefer);
      const proxy = new Proxy({}, { get: (_, name) => (...args) => vmia[name](...args) });
      desktop = new Desktop(screen, proxy, undefined);
    }
    vmia = await Vmia.load(mod, {
      stdout: bytes => self.postMessage({ type: 'output', bytes }),
      stderr: bytes => self.postMessage({ type: 'output', bytes }),
      network,
      display: desktop || undefined,
    });
    if (rootfsBytes) {
      vmia.image('alpine', rootfsBytes);
    } else {
      vmia.imageSource('alpine', lazyRootfsSize, makeSyncRangeReader(data.rootfsUrl, lazyRootfsSize, 524288, 256));
    }
    let aotTag = '';
    if (data.aotUrl) {
      self.postMessage({ type: 'status', text: `Loading AOT index ${data.aotUrl}...` });
      const aotRes = await fetch(data.aotUrl);
      if (!aotRes.ok) throw new Error(`HTTP ${aotRes.status} for ${data.aotUrl}`);
      const aotIdx = new Uint8Array(await aotRes.arrayBuffer());
      const base = data.aotUrl + '.d/';
      const cache = new Map();
      const loadMod = name => {
        if (!cache.has(name)) {
          cache.set(name, fetch(base + name + '.wasm').then(async r => {
            if (!r.ok) throw new Error(`HTTP ${r.status} for ${base + name}.wasm`);
            return WebAssembly.compile(await r.arrayBuffer());
          }));
        }
        return cache.get(name);
      };
      const num = vmia.aot(aotIdx, loadMod);
      if (num >= 0) {
        const mods = vmia.aotModules(num);
        self.postMessage({ type: 'status', text: `Preloading ${mods.length} AOT modules...` });
        await Promise.allSettled(mods.map(m => loadMod(m.name)));
      }
      aotTag = ', aot';
    }
    const dt = Math.round(performance.now() - t0);
    const rootfsTag = lazyRootfsSize ? `, lazyRootfs=${(lazyRootfsSize / 1048576).toFixed(0)}MiB` : '';
    const netTag = wisp ? `, net=${wisp}` : ', offline';

    if (data.snapBytes || data.snapUrl) {
      if (desktop) {
        desktop.input({ type: 'screen', width: data.width, height: data.height, ratio: data.ratio });
        vmia.screen(data.width, data.height);
      }
      if (data.snapBytes) {
        const snap = new Uint8Array(data.snapBytes);
        vmia.snapshotSource(snap.length, (off, len, dst) => {
          const o = Number(off);
          dst.set(snap.subarray(o, o + len));
          return 0;
        });
      } else {
        const { size, etag } = await headHttpSize(data.snapUrl);
        vmia.snapshotSource(size, makeSyncRangeReader(data.snapUrl, size, 1048576, 64), {
          url: data.snapUrl,
          etag,
        });
      }
      const modeTag = data.snapBytes ? 'snapshot' : 'lazy COS snapshot';
      const dispTag = desktop ? ` (${screen.kind})` : '';
      self.postMessage({ type: 'ready', mode: 'restore', text: `Ready (${modeTag}${dispTag}) in ${dt} ms (Blob Worker${rootfsTag}${aotTag}${netTag})` });
      const args = ['restore', '--lazy', '--root', 'alpine', '--remap', '/', '--remap', '/tmp'];
      if (wisp) args.push('--egress', wisp);
      args.push('/snap');
      const code = await vmia.run(args, { stdin: true });
      self.postMessage({ type: 'exit', code });
    } else if (data.gui && desktop) {
      desktop.input({ type: 'screen', width: data.width, height: data.height, ratio: data.ratio });
      vmia.screen(data.width, data.height);
      const guiCmd = data.gui.length ? data.gui : ['/usr/bin/weston', '--backend=wayland', '--renderer=pixman', '--fullscreen'];
      self.postMessage({ type: 'ready', mode: 'gui', text: `Desktop (${screen.kind}) in ${dt} ms (Blob Worker${rootfsTag}${aotTag}${netTag})` });
      const args = ['run', '--gui', '-w', '/root'];
      if (wisp) args.push('--egress', wisp);
      args.push('alpine', ...guiCmd);
      const code = await vmia.run(args);
      self.postMessage({ type: 'exit', code });
    } else {
      const cmd = data.cmd && data.cmd.length ? data.cmd : ['/bin/sh', '-l'];
      self.postMessage({ type: 'ready', mode: 'run', text: `Ready in ${dt} ms (Blob Worker, COOP=${self.crossOriginIsolated ? 'on' : 'off'}${rootfsTag}${netTag})` });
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
        f"const {{ evdevKey }} = (() => {{\n{keys_js}\nreturn {{ evdevKey }};\n}})();\n"
        f"const {{ createScreen }} = (() => {{\n{screen_js}\nreturn {{ createScreen }};\n}})();\n"
        f"const {{ Desktop }} = (() => {{\n{desktop_js}\nreturn {{ Desktop }};\n}})();\n"
        f"const {{ netImports }} = (() => {{\n{net_js}\nreturn {{ netImports }};\n}})();\n"
        f"{vmia_js}\n{runner}"
    )


def build_shell_html(runtime: Path, title: str, default_cmd: list[str],
                     default_wisp: str = "", default_rootfs_url: str = "",
                     default_snap_url: str = "", default_aot_url: str = "",
                     default_gui: str = "") -> bytes:
    xterm_css = (runtime / "third_party/xterm/xterm.css").read_text("utf-8")
    xterm_js = wrap_es_module_global((runtime / "third_party/xterm/xterm.mjs").read_text("utf-8"))
    fit_js = wrap_es_module_global((runtime / "third_party/xterm/addon-fit.mjs").read_text("utf-8"))
    worker_js = build_worker_source(runtime)
    # Escape </script> inside inline JS payloads so HTML parser never terminates early.
    safe_worker_json = json.dumps(worker_js).replace("</", "<\\/")
    cfg_json = json.dumps({
        "cmd": default_cmd,
        "wisp": default_wisp,
        "rootfsUrl": default_rootfs_url,
        "snapUrl": default_snap_url,
        "aotUrl": default_aot_url,
        "gui": default_gui,
    }).replace("</", "<\\/")

    html = f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>{title}</title>
<style>
{xterm_css}
html,body{{margin:0;height:100%;background:#101010;color:#d4d4d4;font:13px/1.4 ui-monospace,Menlo,Consolas,monospace;display:flex;flex-direction:column}}
#bar{{display:flex;align-items:center;gap:8px;padding:6px 12px;background:#1b1b1b;border-bottom:1px solid #2d2d2d;flex:0 0 auto;flex-wrap:wrap}}
#title{{font-weight:600;color:#fff}}
#status{{flex:1;color:#9cdcfe;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;min-width:160px}}
#status.failed{{color:#f48771}}
button{{background:#2d2d2d;color:#e0e0e0;border:1px solid #444;border-radius:4px;padding:3px 10px;cursor:pointer;font:inherit}}
button:hover{{background:#3c3c3c}}
#terminal{{flex:1;min-height:0;padding:4px;position:relative}}
#screen{{display:none;flex:1;width:100%;min-height:0;background:#000;outline:none}}
body.desktop #screen{{display:block}}
body.desktop #terminal{{flex:0 0 140px;border-top:1px solid #2d2d2d}}
body.dragover #terminal::after{{content:'Drop ELF / EXE to execute, or .snap to restore';position:absolute;inset:8px;border:2px dashed #4ec9b0;background:rgba(16,16,16,0.88);color:#4ec9b0;display:flex;align-items:center;justify-content:center;font-size:16px;pointer-events:none;z-index:10}}
</style>
</head>
<body>
<div id="bar">
  <span id="title">{title}</span>
  <span id="status">Booting VMIA single-file HTML...</span>
  <button id="runFileBtn" title="Pick a local Linux ELF or Windows EXE to run inside VMIA">Run ELF/EXE</button>
  <button id="wispBtn" title="Configure Wisp WebSocket relay URL">Net</button>
  <button id="loadBtn" title="Restore a local .snap memory snapshot (or drag & drop)">Load .snap</button>
  <button id="snapBtn" title="Save live process memory snapshot (.snap)">Snapshot</button>
  <input id="runFileInput" type="file" hidden>
  <input id="snapFile" type="file" accept=".snap,application/octet-stream" hidden>
</div>
<canvas id="screen" tabindex="0"></canvas>
<div id="terminal"></div>
<script>
{xterm_js}
{fit_js}
</script>
<script>
(() => {{
  const WORKER_SRC = {safe_worker_json};
  const CFG = {cfg_json};
  const query = new URLSearchParams(location.search);
  let wispUrl = query.get('wisp') === 'off' ? '' : (query.get('wisp') || CFG.wisp || '');
  const rootfsUrl = query.get('rootfs') || CFG.rootfsUrl || '';
  const snapUrl = query.get('snap') || query.get('restore') || CFG.snapUrl || '';
  const aotUrl = query.get('aot') === 'off' ? '' : (query.get('aot') || CFG.aotUrl || '');
  const guiRaw = query.get('gui') === 'off' ? '' : (query.has('gui') ? (query.get('gui') || CFG.gui || '/usr/local/bin/vmia-desktop') : (CFG.gui || ''));
  const guiCmd = guiRaw ? guiRaw.split(' ').filter(Boolean) : null;
  const screenEl = document.getElementById('screen');
  let canvasTransferred = false;

  const statusEl = document.getElementById('status');
  const runFileBtn = document.getElementById('runFileBtn');
  const runFileInput = document.getElementById('runFileInput');
  const snapBtn = document.getElementById('snapBtn');
  const loadBtn = document.getElementById('loadBtn');
  const wispBtn = document.getElementById('wispBtn');
  const snapFile = document.getElementById('snapFile');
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

  const enc = new TextEncoder();
  let cachedWasm = null;
  let cachedRootfs = null;
  let activeWorker = null;
  let isRestoreMode = false;
  let pipeLine = '';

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

  term.onData(text => {{
    if (!activeWorker) return;
    if (!isRestoreMode) {{
      activeWorker.postMessage({{ type: 'input', bytes: enc.encode(text) }});
      return;
    }}
    for (const ch of text) {{
      if (ch === '\\r' || ch === '\\n') {{
        term.write('\\r\\n');
        activeWorker.postMessage({{ type: 'stdin', bytes: enc.encode(pipeLine + '\\n') }});
        pipeLine = '';
      }} else if (ch === '\\x7f' || ch === '\\b') {{
        if (pipeLine.length) {{ pipeLine = pipeLine.slice(0, -1); term.write('\\b \\b'); }}
      }} else {{
        pipeLine += ch;
        term.write(ch);
      }}
    }}
  }});
  term.onBinary(text => activeWorker?.postMessage({{ type: 'input', bytes: Uint8Array.from(text, c => c.charCodeAt(0)) }}));
  term.onResize(({{ cols, rows }}) => activeWorker?.postMessage({{ type: 'resize', cols, rows }}));
  new ResizeObserver(() => fit.fit()).observe(document.getElementById('terminal'));

  function startInstance(overrideSnapBytes = null, overrideSnapUrl = '') {{
    if (activeWorker) {{ activeWorker.terminate(); activeWorker = null; }}
    isRestoreMode = !!(overrideSnapBytes || overrideSnapUrl);
    term.options.convertEol = isRestoreMode;
    pipeLine = '';

    let worker = null;
    try {{
      const blob = new Blob([WORKER_SRC], {{ type: 'text/javascript' }});
      worker = new Worker(URL.createObjectURL(blob));
    }} catch (e) {{
      worker = null;
    }}
    if (!worker) {{
      startMainThreadFallback(overrideSnapBytes);
      return;
    }}
    activeWorker = worker;
    worker.onmessage = ({{ data }}) => {{
      if (data.type === 'output') term.write(data.bytes);
      else if (data.type === 'status' || data.type === 'ready') say(data.text, !!data.failed);
      else if (data.type === 'exit') say(`Guest exited (${{data.code}})`);
      else if (data.type === 'snapshot') {{
        window.__vmiaLastSnapshot = new Uint8Array(data.bytes);
        const a = document.createElement('a');
        a.href = URL.createObjectURL(new Blob([data.bytes], {{ type: 'application/octet-stream' }}));
        a.download = 'vmia.snap';
        a.click();
        say(`Saved vmia.snap (${{data.bytes.length}} bytes)`);
      }}
    }};
    const wasmCopy = cachedWasm.slice().buffer;
    const rootfsCopy = cachedRootfs ? cachedRootfs.slice().buffer : null;
    const snapCopy = overrideSnapBytes ? overrideSnapBytes.slice().buffer : null;
    const transfers = [wasmCopy];
    if (rootfsCopy) transfers.push(rootfsCopy);
    if (snapCopy) transfers.push(snapCopy);
    const startMsg = {{
      type: 'start',
      wasmBytes: wasmCopy,
      rootfsBytes: rootfsCopy,
      rootfsUrl: rootfsCopy ? '' : rootfsUrl,
      aotUrl,
      snapBytes: snapCopy,
      snapUrl: snapCopy ? '' : overrideSnapUrl,
      cmd: CFG.cmd,
      wisp: wispUrl,
      cols: term.cols,
      rows: term.rows,
    }};
    if (guiCmd && !canvasTransferred && screenEl.transferControlToOffscreen) {{
      document.body.classList.add('desktop');
      term.options.convertEol = true;
      fit.fit();
      const ratio = devicePixelRatio || 1;
      const w = Math.max(1, Math.round(screenEl.clientWidth));
      const h = Math.max(1, Math.round(screenEl.clientHeight));
      const offscreen = screenEl.transferControlToOffscreen();
      offscreen.width = Math.round(w * ratio);
      offscreen.height = Math.round(h * ratio);
      canvasTransferred = true;
      startMsg.gui = guiCmd;
      startMsg.canvas = offscreen;
      startMsg.width = w;
      startMsg.height = h;
      startMsg.ratio = ratio;
      startMsg.prefer = query.get('screen') ? [query.get('screen'), '2d', 'webgl2', 'webgpu'] : ['2d', 'webgl2', 'webgpu'];
      transfers.push(offscreen);
      new ResizeObserver(() => activeWorker?.postMessage({{
        type: 'screen',
        width: Math.max(1, Math.round(screenEl.clientWidth)),
        height: Math.max(1, Math.round(screenEl.clientHeight)),
        ratio: devicePixelRatio || 1,
      }})).observe(screenEl);
      const at = ev => {{ const r = screenEl.getBoundingClientRect(); return {{ x: ev.clientX - r.left, y: ev.clientY - r.top }}; }};
      screenEl.onpointermove = ev => activeWorker?.postMessage({{ type: 'pointer', ...at(ev) }});
      screenEl.onpointerleave = () => activeWorker?.postMessage({{ type: 'leave' }});
      screenEl.onpointerdown = ev => {{ screenEl.focus(); screenEl.setPointerCapture(ev.pointerId); activeWorker?.postMessage({{ type: 'pointer', ...at(ev) }}); activeWorker?.postMessage({{ type: 'button', button: ev.button, pressed: true }}); }};
      screenEl.onpointerup = ev => activeWorker?.postMessage({{ type: 'button', button: ev.button, pressed: false }});
      screenEl.oncontextmenu = ev => ev.preventDefault();
      screenEl.addEventListener('wheel', ev => {{ ev.preventDefault(); const u = ev.deltaMode === 1 ? 16 : ev.deltaMode === 2 ? screenEl.clientHeight : 1; activeWorker?.postMessage({{ type: 'wheel', dx: ev.deltaX * u, dy: ev.deltaY * u }}); }}, {{ passive: false }});
      const sendKey = pressed => ev => {{ ev.preventDefault(); activeWorker?.postMessage({{ type: 'key', code: ev.code, pressed, shift: ev.shiftKey, ctrl: ev.ctrlKey, alt: ev.altKey, meta: ev.metaKey, capsLock: ev.getModifierState('CapsLock') }}); }};
      screenEl.onkeydown = sendKey(true);
      screenEl.onkeyup = sendKey(false);
    }}
    worker.postMessage(startMsg, transfers);
  }}

  async function startMainThreadFallback(overrideSnapBytes) {{
    say('Blob Worker blocked; running cooperatively on main thread...');
    const t0 = performance.now();
    const fn = new Function(WORKER_SRC.replace(/self\\.onmessage[\\s\\S]*$/, 'return {{ Vmia, WispNetwork }};'));
    const {{ Vmia, WispNetwork }} = fn();
    const mod = await WebAssembly.compile(cachedWasm);
    let rootfs = cachedRootfs;
    if (!rootfs && rootfsUrl) {{
      const r = await fetch(rootfsUrl);
      if (!r.ok) throw new Error(`rootfs HTTP ${{r.status}}`);
      rootfs = new Uint8Array(await r.arrayBuffer());
    }}
    const vmia = await Vmia.load(mod, {{
      stdout: b => term.write(b),
      stderr: b => term.write(b),
      network: wispUrl ? new WispNetwork() : undefined,
    }});
    mainThreadVmia = vmia;
    vmia.image('alpine', rootfs);
    snapBtn.onclick = () => {{
      const snap = vmia.snapshot();
      if (!snap) {{ say('Snapshot unavailable', true); return; }}
      window.__vmiaLastSnapshot = snap;
      const a = document.createElement('a');
      a.href = URL.createObjectURL(new Blob([snap], {{ type: 'application/octet-stream' }}));
      a.download = 'vmia.snap';
      a.click();
      say(`Saved vmia.snap (${{snap.length}} bytes)`);
    }};
    const dt = Math.round(performance.now() - t0);
    say(`Ready in ${{dt}} ms (Main Thread, COOP=${{crossOriginIsolated ? 'on' : 'off'}}${{wispUrl ? ', net=' + wispUrl : ', offline'}})`);
    if (overrideSnapBytes) {{
      vmia.snapshotSource(overrideSnapBytes.length, (off, len, dst) => {{
        const o = Number(off); dst.set(overrideSnapBytes.subarray(o, o + len)); return 0;
      }});
      const args = ['restore', '--lazy', '--root', 'alpine', '--remap', '/', '--remap', '/tmp'];
      if (wispUrl) args.push('--egress', wispUrl);
      args.push('/snap');
      const code = await vmia.run(args, {{ stdin: true }});
      say(`Guest exited (${{code}})`);
    }} else {{
      const args = ['run', '-w', '/root'];
      if (wispUrl) args.push('--egress', wispUrl);
      args.push('alpine', ...CFG.cmd);
      const code = await vmia.run(args, {{ terminal: {{ cols: term.cols, rows: term.rows }} }});
      say(`Guest exited (${{code}})`);
    }}
  }}

  async function loadSnapshotBytes(bytes, label) {{
    term.reset();
    say(`Restoring ${{label}} (${{bytes.length}} bytes)...`);
    startInstance(bytes, '');
  }}
  window.__vmiaLoadSnapshot = (bytes) => loadSnapshotBytes(new Uint8Array(bytes), 'in-memory.snap');
  window.__vmiaTakeSnapshot = () => activeWorker?.postMessage({{ type: 'snapshot' }});

  let mainThreadVmia = null;
  let arm64Worker = null;
  let arm64Ready = null;
  let cachedWasmArm64 = null;
  let cachedRootfsArm64 = null;

  async function ensureArm64Worker() {{
    if (arm64Ready) return arm64Ready;
    arm64Ready = (async () => {{
      if (!cachedWasmArm64) {{
        const [w, r] = await Promise.all([
          decodeSlot('vmia-wasm-aarch64'),
          decodeSlot('vmia-rootfs-aarch64'),
        ]);
        cachedWasmArm64 = w;
        cachedRootfsArm64 = r;
      }}
      if (!cachedWasmArm64 || !cachedRootfsArm64) return null;
      say('Starting embedded AArch64 engine...');
      const blob = new Blob([WORKER_SRC], {{ type: 'text/javascript' }});
      const w = new Worker(URL.createObjectURL(blob));
      arm64Worker = w;
      return new Promise((resolve, reject) => {{
        w.onmessage = ({{ data }}) => {{
          if (data.type === 'output') term.write(data.bytes);
          else if (data.type === 'ready') {{ say(data.text.replace('Ready', 'AArch64 Ready')); resolve(w); }}
          else if (data.type === 'status') say(data.text, !!data.failed);
        }};
        w.onerror = e => reject(new Error(e.message || 'arm64 worker error'));
        const wCopy = cachedWasmArm64.slice();
        const rCopy = cachedRootfsArm64.slice();
        w.postMessage({{
          type: 'start',
          wasmBytes: wCopy.buffer,
          rootfsBytes: rCopy.buffer,
          cmd: ['/bin/sh', '-l'],
          cols: term.cols,
          rows: term.rows,
          wisp: wispUrl,
        }}, [wCopy.buffer, rCopy.buffer]);
      }});
    }})();
    return arm64Ready;
  }}

  async function dropHostFile(name, bytes) {{
    const raw = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const isElf = raw.length >= 20 && raw[0] === 0x7f && raw[1] === 0x45 && raw[2] === 0x4c && raw[3] === 0x46;
    const eMachine = isElf ? (raw[18] | (raw[19] << 8)) : 0;
    if (isElf && eMachine === 183) {{
      const w = await ensureArm64Worker();
      if (!w) {{
        term.write(`\\r\\n[arm64 ELF detected: ${{name}}, but this bundle was built without --wasm-aarch64]\\r\\n`);
        say(`arm64 ELF ${{name}} requires --wasm-aarch64 bundle`, true);
        return;
      }}
      term.write(`\\r\\n\\x1b[36m[arm64 engine] executing /tmp/${{name}} (${{raw.length}} B)\\x1b[0m\\r\\n`);
      const copy = raw.slice();
      w.postMessage({{ type: 'drop_file', name, bytes: copy, run: true }}, [copy.buffer]);
      say(`Dropped arm64 ELF ${{name}} (${{raw.length}} B) -> AArch64 /tmp/${{name}}`);
      return;
    }}
    if (activeWorker) {{
      const copy = raw.slice();
      activeWorker.postMessage({{ type: 'drop_file', name, bytes: copy, run: true }}, [copy.buffer]);
      say(`Dropped ${{name}} (${{raw.length}} B) -> /tmp/${{name}}`);
    }} else if (mainThreadVmia) {{
      const safeName = String(name || 'dropped.bin').replace(/[^A-Za-z0-9._-]/g, '_');
      const rc = mainThreadVmia.writeTmpFile(safeName, raw, 0o755);
      if (rc !== 0) {{ say(`Drop failed (${{rc}})`, true); return; }}
      const isExe = raw.length >= 2 && raw[0] === 0x4d && raw[1] === 0x5a;
      const cmd = isElf ? `/tmp/${{safeName}}\\n` : isExe
        ? `[ -e /proc/sys/fs/binfmt_misc/DOSWin ] || echo ':DOSWin:M::MZ::/usr/bin/wine:' > /proc/sys/fs/binfmt_misc/register 2>/dev/null; if [ -x /usr/bin/wine ]; then /tmp/${{safeName}}; else echo "[EXE detected: /tmp/${{safeName}} (${{raw.length}} bytes)] binfmt_misc -> /usr/bin/wine (Wine not installed in this image)"; fi\\n`
        : `ls -lh /tmp/${{safeName}}\\n`;
      mainThreadVmia.input(enc.encode(cmd));
      say(`Dropped ${{safeName}} (${{raw.length}} B) -> /tmp/${{safeName}}`);
    }}
  }}
  window.__vmiaDropFile = dropHostFile;

  runFileBtn.onclick = () => runFileInput.click();
  runFileInput.onchange = async () => {{
    const f = runFileInput.files?.[0];
    if (!f) return;
    runFileInput.value = '';
    dropHostFile(f.name, new Uint8Array(await f.arrayBuffer()));
  }};
  snapBtn.onclick = () => activeWorker?.postMessage({{ type: 'snapshot' }});
  loadBtn.onclick = () => snapFile.click();
  snapFile.onchange = async () => {{
    const f = snapFile.files?.[0];
    if (!f) return;
    snapFile.value = '';
    await loadSnapshotBytes(new Uint8Array(await f.arrayBuffer()), f.name);
  }};
  wispBtn.onclick = () => {{
    const next = prompt('Wisp WebSocket relay URL (empty to disable):', wispUrl);
    if (next === null) return;
    wispUrl = next.trim();
    term.reset();
    startInstance(null, snapUrl);
  }};

  // Drag & drop .snap to restore, or any ELF / EXE / script to write into /tmp and run immediately.
  window.addEventListener('dragover', e => {{ e.preventDefault(); document.body.classList.add('dragover'); }});
  window.addEventListener('dragleave', e => {{ if (e.target === document.documentElement || e.target === document.body) document.body.classList.remove('dragover'); }});
  window.addEventListener('drop', async e => {{
    e.preventDefault();
    document.body.classList.remove('dragover');
    const f = e.dataTransfer?.files?.[0];
    if (!f) return;
    const bytes = new Uint8Array(await f.arrayBuffer());
    const isSnap = f.name.toLowerCase().endsWith('.snap') ||
      (bytes.length >= 4 && bytes[0] === 0x56 && bytes[1] === 0x4d && bytes[2] === 0x49 && bytes[3] === 0x41);
    if (isSnap) await loadSnapshotBytes(bytes, f.name);
    else dropHostFile(f.name, bytes);
  }});

  async function boot() {{
    say('Decoding embedded VMIA slots...');
    const [wasmBytes, rootfsBytes, embeddedSnap] = await Promise.all([
      decodeSlot('vmia-wasm'),
      decodeSlot('vmia-rootfs'),
      decodeSlot('vmia-snap'),
    ]);
    if (!wasmBytes) throw new Error('missing embedded vmia-wasm slot');
    cachedWasm = wasmBytes;
    cachedRootfs = rootfsBytes;
    startInstance(embeddedSnap, snapUrl);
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
    shell_raw = build_shell_html(
        runtime,
        args.title,
        args.cmd.split(),
        default_wisp=args.wisp or "",
        default_rootfs_url=args.rootfs_url or "",
        default_snap_url=args.snap_url or "",
        default_aot_url=args.aot_url or "",
        default_gui=args.gui or "",
    )
    wasm_raw = Path(args.wasm).read_bytes()
    rootfs_raw = Path(args.rootfs).read_bytes() if args.rootfs else None
    snap_raw = Path(args.snapshot).read_bytes() if args.snapshot else None

    # Fixed slot 0: HTML+JS+xterm+Wisp shell [0x00000000, WASM_OFFSET)
    wasm_off = max(WASM_OFFSET, align_up(len(shell_raw), PAGE))
    shell_slot = pad_html_comment(shell_raw, wasm_off)

    # Fixed slot 1: vmia.wasm [wasm_off, rootfs_off)
    wasm_block, wasm_gz, wasm_sha = encode_slot("vmia-wasm", wasm_raw)
    rootfs_off = max(ROOTFS_OFFSET, align_up(wasm_off + len(wasm_block), PAGE))
    wasm_slot = pad_html_comment(wasm_block, rootfs_off - wasm_off)

    # Optional slot 2: rootfs.pack [rootfs_off, snap_off) (4 KiB aligned; omitted in thin COS mode)
    rootfs_slot = b""
    rootfs_meta = None
    rootfs_gz = 0
    cursor = rootfs_off
    if rootfs_raw is not None:
        rootfs_block, rootfs_gz, rootfs_sha = encode_slot("vmia-rootfs", rootfs_raw)
        rootfs_slot_len = align_up(len(rootfs_block), PAGE)
        rootfs_slot = pad_html_comment(rootfs_block, rootfs_slot_len)
        rootfs_meta = [rootfs_off, rootfs_slot_len, len(rootfs_raw), rootfs_sha]
        cursor = rootfs_off + rootfs_slot_len

    # Optional slot 3: snapshot.snap [cursor, ...] (4 KiB aligned)
    snap_slot = b""
    snap_meta = None
    if snap_raw is not None:
        snap_block, _, snap_sha = encode_slot("vmia-snap", snap_raw)
        snap_slot_len = align_up(len(snap_block), PAGE)
        snap_slot = pad_html_comment(snap_block, snap_slot_len)
        snap_meta = [cursor, snap_slot_len, len(snap_raw), snap_sha]
        cursor += snap_slot_len

    # Optional slots 4 & 5: dual-arch AArch64 wasm + rootfs (4 KiB aligned)
    arm64_wasm_slot = b""
    arm64_rootfs_slot = b""
    if args.wasm_aarch64:
        a_wasm_raw = Path(args.wasm_aarch64).read_bytes()
        a_wasm_blk, a_wasm_gz, _ = encode_slot("vmia-wasm-aarch64", a_wasm_raw)
        a_wasm_len = align_up(len(a_wasm_blk), PAGE)
        arm64_wasm_slot = pad_html_comment(a_wasm_blk, a_wasm_len)
        cursor += a_wasm_len
    if args.rootfs_aarch64:
        a_root_raw = Path(args.rootfs_aarch64).read_bytes()
        a_root_blk, a_root_gz, _ = encode_slot("vmia-rootfs-aarch64", a_root_raw)
        a_root_len = align_up(len(a_root_blk), PAGE)
        arm64_rootfs_slot = pad_html_comment(a_root_blk, a_root_len)
        cursor += a_root_len

    meta = {
        "v": 1,
        "shell": [SHELL_OFFSET, wasm_off],
        "wasm": [wasm_off, rootfs_off - wasm_off, len(wasm_raw), wasm_sha],
    }
    if rootfs_meta:
        meta["rootfs"] = rootfs_meta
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
        f.write(arm64_wasm_slot)
        f.write(arm64_rootfs_slot)
        f.write(footer)

    total = out_path.stat().st_size
    mode = "offline" if rootfs_meta else "thin-remote"
    print(f"build_html: wrote {out_path} ({total / 1048576:.2f} MiB, mode={mode})")
    print(f"  shell : 0x{SHELL_OFFSET:08x} .. 0x{wasm_off:08x} ({len(shell_raw)} B raw / {wasm_off // 1024} KiB fixed)")
    print(f"  wasm  : 0x{wasm_off:08x} .. 0x{rootfs_off:08x} ({wasm_gz // 1024} KiB gz / {(rootfs_off - wasm_off) // 1024} KiB fixed)")
    if rootfs_meta:
        print(f"  rootfs: 0x{rootfs_off:08x} .. 0x{cursor:08x} ({rootfs_gz // 1024} KiB gz / {rootfs_meta[1] // 1024} KiB aligned)")
    elif args.rootfs_url:
        print(f"  rootfs: remote ({args.rootfs_url})")
    if snap_meta:
        print(f"  snap  : 0x{snap_meta[0]:08x} .. 0x{snap_meta[0] + snap_meta[1]:08x} ({len(snap_raw) // 1024} KiB raw)")
    elif args.snap_url:
        print(f"  snap  : lazy remote ({args.snap_url})")
    print(f"  footer: 0x{total - FOOTER_SIZE:08x} .. 0x{total:08x} ({FOOTER_SIZE} B VMIAHTML1)")


def cmd_inspect(path: Path) -> None:
    meta = parse_footer(path)
    print(f"{path} ({path.stat().st_size} bytes):")
    print(json.dumps(meta, indent=2))


def cmd_patch_rootfs(html_path: Path, new_rootfs_path: Path) -> None:
    meta = parse_footer(html_path)
    rootfs_off = meta["rootfs"][0] if "rootfs" in meta else (meta["wasm"][0] + meta["wasm"][1])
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
    ap.add_argument("--rootfs", help="path to ELFROOT3 rootfs.pack (embedded offline mode)")
    ap.add_argument("--wasm-aarch64", default="", help="optional stripped vmia-aarch64.wasm for dual-arch ELF drag-and-drop")
    ap.add_argument("--rootfs-aarch64", default="", help="optional ELFROOT3 alpine-aarch64.pack for dual-arch ELF drag-and-drop")
    ap.add_argument("--rootfs-url", default="", help="remote CORS URL for rootfs.pack (thin ~2 MiB mode)")
    ap.add_argument("--aot-url", default="", help="optional remote CORS URL for rootfs.aot (expects .d/<hash>.wasm beside it)")
    ap.add_argument("--snapshot", help="optional embedded VMIASNAP snapshot")
    ap.add_argument("--snap-url", default="", help="optional remote CORS HTTP Range URL for lazy snapshot restore")
    ap.add_argument("--gui", default="", help="default GUI command to open desktop mode automatically (overridden by ?gui=)")
    ap.add_argument("--cmd", default="/bin/sh -l", help="default guest command (default: '/bin/sh -l')")
    ap.add_argument("--wisp", default="", help="default Wisp WebSocket relay URL (ws:// or wss://)")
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
        if not args.wasm or not args.output or (not args.rootfs and not args.rootfs_url):
            ap.error("--wasm, -o/--output, and one of --rootfs or --rootfs-url are required")
        cmd_build(args)


if __name__ == "__main__":
    main()
