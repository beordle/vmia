// Browser compatibility layer for VMIA WebAssembly (Chromium / Safari / Firefox).
//
// Bridges the behavioral gaps between Node.js and browser Web Workers:
// 1. WHATWG TextDecoder throws TypeError on SharedArrayBuffer-backed views -> safeDecodeUtf8()
// 2. Browsers have no local HTTP hostfs daemon -> POSIX-compliant createMemoryHostFS()
// 3. COOP/COEP + SharedArrayBuffer + SIMD/Threads capability detection -> detectBrowserCapabilities()
// 4. High-level cached Web Worker runner -> runInBrowserSandbox()

import { Vmia } from './vmia.mjs';

const _sharedDec = new TextDecoder();

/**
 * WHATWG-safe UTF-8 decode that copies SharedArrayBuffer-backed views before decoding.
 * Prevents `TypeError: The provided ArrayBufferView value must not be shared.` in browsers.
 */
export function safeDecodeUtf8(bytes, decoder = _sharedDec, options = undefined) {
  if (!bytes || bytes.byteLength === 0) return '';
  const view = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  const safe = (typeof SharedArrayBuffer !== 'undefined' && view.buffer instanceof SharedArrayBuffer)
    ? view.slice()
    : view;
  return options ? decoder.decode(safe, options) : decoder.decode(safe);
}

/**
 * Detect browser runtime capabilities required for multi-threaded vmia.wasm.
 */
export function detectBrowserCapabilities() {
  const hasSAB = typeof SharedArrayBuffer !== 'undefined';
  const isolated = typeof crossOriginIsolated !== 'undefined' ? !!crossOriginIsolated : false;
  const hasWorkers = typeof Worker === 'function';
  const cores = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 4;
  const ua = (typeof navigator !== 'undefined' && navigator.userAgent) || '';
  const isWebKit = /AppleWebKit\//.test(ua) && !/Chrome\/|Chromium\/|Edg\/|OPR\/|Firefox\/|FxiOS\//.test(ua);
  const canMultiThread = hasSAB && isolated && hasWorkers;
  return {
    sharedArrayBuffer: hasSAB,
    crossOriginIsolated: isolated,
    workers: hasWorkers,
    canMultiThread,
    cores,
    recommendedThreads: canMultiThread ? Math.max(1, Math.min(4, cores)) : 1,
    isWebKit,
  };
}

/**
 * POSIX-compliant in-memory `/workspace` hostfs for browser Web Workers.
 * Implements the exact return-code contract expected by `vmia.mjs` `hostfsImports`:
 *   - `open` returns boolean (true = ok, false = -1)
 *   - `ftruncate`, `unlink`, `mkdir`, `rename`, `chmod`, `symlink` return 0 (ok) or -1 (err)
 *   - `readdir` returns `Array<{ name: string, isDir: boolean }>`
 */
export function createMemoryHostFS(initialFiles = {}, { mountPrefix = '/workspace', initialDirs = ['out'] } = {}) {
  const files = new Map();
  const dirs = new Set(['', '/']);
  const prefixRe = new RegExp(`^${mountPrefix.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')}/?`);
  const enc = new TextEncoder();

  const norm = (p) => String(p || '').replace(prefixRe, '').replace(/^\/+/, '').replace(/\/+$/, '');
  const ensureDir = (p) => {
    const parts = norm(p).split('/').filter(Boolean);
    let cur = '';
    for (const part of parts) {
      cur = cur ? `${cur}/${part}` : part;
      dirs.add(cur);
    }
  };

  for (const d of initialDirs) ensureDir(d);
  for (const [k, v] of Object.entries(initialFiles)) {
    const np = norm(k);
    const dir = np.includes('/') ? np.slice(0, np.lastIndexOf('/')) : '';
    if (dir) ensureDir(dir);
    files.set(np, v instanceof Uint8Array ? v : enc.encode(String(v)));
  }

  const hostfs = {
    fstat(p) {
      const np = norm(p);
      if (dirs.has(np)) return { size: 0, isDir: true, isSymlink: false, mode: 0o755, mtime: 0 };
      const f = files.get(np);
      if (f) return { size: f.byteLength, isDir: false, isSymlink: false, mode: 0o644, mtime: 0 };
      return null;
    },
    open(p, create, trunc) {
      const np = norm(p);
      if (create && !files.has(np)) {
        const dir = np.includes('/') ? np.slice(0, np.lastIndexOf('/')) : '';
        if (dir) ensureDir(dir);
        files.set(np, new Uint8Array(0));
      }
      if (trunc && files.has(np)) files.set(np, new Uint8Array(0));
      return files.has(np) || dirs.has(np);
    },
    pread(p, off, len) {
      const f = files.get(norm(p));
      if (!f) return null;
      return f.subarray(off, Math.min(f.byteLength, off + len));
    },
    pwrite(p, off, bytes) {
      const np = norm(p);
      const dir = np.includes('/') ? np.slice(0, np.lastIndexOf('/')) : '';
      if (dir) ensureDir(dir);
      const old = files.get(np) || new Uint8Array(0);
      const end = Math.max(old.byteLength, off + bytes.byteLength);
      const next = new Uint8Array(end);
      next.set(old, 0);
      next.set(bytes, off);
      files.set(np, next);
      return bytes.byteLength;
    },
    ftruncate(p, sz) {
      const np = norm(p);
      const old = files.get(np) || new Uint8Array(0);
      files.set(np, old.slice(0, sz));
      return 0;
    },
    unlink(p) {
      const np = norm(p);
      if (files.delete(np)) return 0;
      if (dirs.delete(np)) return 0;
      return -1;
    },
    mkdir(p) {
      ensureDir(p);
      return 0;
    },
    readdir(p) {
      const np = norm(p);
      const prefix = np ? `${np}/` : '';
      const seen = new Map();
      for (const k of files.keys()) {
        if (k.startsWith(prefix)) {
          const rest = k.slice(prefix.length);
          const slash = rest.indexOf('/');
          const name = slash >= 0 ? rest.slice(0, slash) : rest;
          if (name && !seen.has(name)) seen.set(name, slash >= 0);
        }
      }
      for (const d of dirs) {
        if (d && d.startsWith(prefix)) {
          const rest = d.slice(prefix.length);
          const name = rest.split('/')[0];
          if (name) seen.set(name, true);
        }
      }
      return [...seen.entries()].map(([name, isDir]) => ({ name, isDir }));
    },
    symlink() { return -1; },
    readlink() { return null; },
    rename(a, b) {
      const na = norm(a), nb = norm(b);
      if (files.has(na)) {
        const dir = nb.includes('/') ? nb.slice(0, nb.lastIndexOf('/')) : '';
        if (dir) ensureDir(dir);
        files.set(nb, files.get(na));
        files.delete(na);
        return 0;
      }
      return -1;
    },
    chmod() { return 0; },
  };

  return { files, dirs, hostfs };
}

const _assetCache = new Map();

async function fetchCachedBytes(url) {
  if (!_assetCache.has(url)) {
    _assetCache.set(url, fetch(url).then((r) => {
      if (!r.ok) throw new Error(`HTTP ${r.status} fetching ${url}`);
      return r.arrayBuffer();
    }).then((buf) => new Uint8Array(buf)));
  }
  return _assetCache.get(url);
}

/**
 * High-level browser runner: downloads & caches vmia.wasm + rootfs.pack,
 * mounts an in-memory /workspace hostfs, executes the guest command, and returns output files.
 */
export async function runInBrowserSandbox({
  wasmUrl,
  rootPackUrl,
  argv,
  env = { LC_ALL: 'C', HOME: '/root' },
  files: initialFiles = {},
  initialDirs = ['out'],
  onStdoutLine = null,
  onStderrLine = null,
  onStage = null,
}) {
  const t0 = performance.now();
  onStage?.('fetch', 0.05);
  const [wasmBytes, packBytes] = await Promise.all([
    fetchCachedBytes(wasmUrl),
    fetchCachedBytes(rootPackUrl),
  ]);

  onStage?.('init', 0.14);
  const { files, hostfs } = createMemoryHostFS(initialFiles, { initialDirs });
  const outDec = new TextDecoder();
  const errDec = new TextDecoder();
  const makeLineHandler = (dec, cb) => (bytes) => {
    if (!cb) return;
    const text = safeDecodeUtf8(bytes, dec, { stream: true });
    for (const line of text.split(/\r?\n/)) {
      if (line.trim()) cb(line);
    }
  };

  const vmia = await Vmia.load(wasmBytes, {
    stdout: makeLineHandler(outDec, onStdoutLine),
    stderr: makeLineHandler(errDec, onStderrLine),
    hostfs,
  });
  vmia.image('root', packBytes);

  const runArgs = ['run', '--root', 'root'];
  for (const [k, v] of Object.entries(env || {})) {
    runArgs.push('-e', `${k}=${v}`);
  }
  runArgs.push(...argv);

  const exitCode = await vmia.run(runArgs);
  const wallSec = (performance.now() - t0) / 1000;
  return { exitCode, files, wallSec };
}
