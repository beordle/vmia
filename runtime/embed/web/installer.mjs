// Reusable "Install = AOT + Warm Snapshot" lifecycle manager for VMIA Web.
//
// Abstracts the two-part installation of any guest app in the browser:
//   1. AOT Optimization: drain pending Tier-1 hot regions + force Tier-2 Super-Module consolidation
//      into OPFS (via AotStore).
//   2. Warm Snapshot: capture a live checkpoint of the warmed-up guest process and persist it in
//      OPFS (`vmia-warm-snaps/<translator>/<appKey>.vmia-snap`) for ~2-3s lazy instant-boot on
//      subsequent visits via `File.slice()` zero-copy range reads.
//
// Completely app-agnostic: keyed by (translator digest, appKey = hash of command + rootfsUrl).

const SNAP_ROOT = 'vmia-warm-snaps';

function fnv1aHex(str) {
  let h1 = 0x811c9dc5 >>> 0;
  let h2 = 0x9e3779b9 >>> 0;
  for (let i = 0; i < str.length; ++i) {
    const c = str.charCodeAt(i);
    h1 = Math.imul(h1 ^ c, 0x01000193) >>> 0;
    h2 = Math.imul(h2 ^ (c + i), 0x85ebca6b) >>> 0;
  }
  return h1.toString(16).padStart(8, '0') + h2.toString(16).padStart(8, '0');
}

async function openSnapDir(translator) {
  try {
    if (!globalThis.navigator?.storage?.getDirectory) return null;
    const root = await navigator.storage.getDirectory();
    const base = await root.getDirectoryHandle(SNAP_ROOT, {create: true});
    const tag = String(translator || 'default').replace(/[^0-9a-f]/gi, '').slice(0, 32) || 'default';
    return await base.getDirectoryHandle(tag, {create: true});
  } catch {
    return null;
  }
}

export class AppInstaller {
  #dir;
  #installing = false;

  constructor(dir) {
    this.#dir = dir;
  }

  static async open(translator) {
    return new AppInstaller(await openSnapDir(translator));
  }

  static appKey({gui = null, command = null, rootfsUrl = 'rootfs.pack', gpu = 'auto'} = {}) {
    const payload = JSON.stringify({
      gui: Array.isArray(gui) ? gui : null,
      command: Array.isArray(command) ? command : null,
      rootfsUrl: String(rootfsUrl || 'rootfs.pack'),
      gpu: gpu ? 1 : 0,
    });
    return fnv1aHex(payload);
  }

  get available() { return Boolean(this.#dir); }
  get installing() { return this.#installing; }

  #snapName(appKey) { return `${appKey}.vmia-snap`; }
  #metaName(appKey) { return `${appKey}.meta.json`; }

  async getWarmMeta(appKey) {
    if (!this.#dir || !appKey) return null;
    try {
      const fh = await this.#dir.getFileHandle(this.#metaName(appKey));
      const file = await fh.getFile();
      return JSON.parse(await file.text());
    } catch {
      return null;
    }
  }

  async loadWarmSnapshot(appKey) {
    if (!this.#dir || !appKey) return null;
    try {
      const meta = await this.getWarmMeta(appKey);
      const snapName = (meta && typeof meta.snapFile === 'string' && meta.snapFile) || this.#snapName(appKey);
      const fh = await this.#dir.getFileHandle(snapName);
      let handle = null;
      if (typeof fh.createSyncAccessHandle === 'function') {
        try {
          handle = await fh.createSyncAccessHandle({mode: 'read-only'});
        } catch {
          handle = null;
        }
      }
      if (handle) {
        const size = handle.getSize();
        if (size < 64) {
          try { handle.close(); } catch {}
          return null;
        }
        return {file: null, handle, size, meta};
      }
      const file = await fh.getFile();
      if (!file || file.size < 64) return null;
      return {file, handle: null, size: file.size, meta};
    } catch {
      return null;
    }
  }

  async saveWarmSnapshot(appKey, blobOrBytes, meta = {}) {
    if (!this.#dir || !appKey) return false;
    const prevMeta = await this.getWarmMeta(appKey);
    const prevSnapName = (prevMeta && typeof prevMeta.snapFile === 'string' && prevMeta.snapFile) || this.#snapName(appKey);
    // Write to a fresh versioned filename so other open tabs running --lazy from the previous
    // snapshot never have their File/SyncAccessHandle invalidated in place.
    const snapName = `warm-${appKey}-${Date.now().toString(36)}.snap`;
    const metaName = this.#metaName(appKey);
    const data = blobOrBytes instanceof Blob ? blobOrBytes : new Blob([blobOrBytes]);
    try {
      const fh = await this.#dir.getFileHandle(snapName, {create: true});
      if (typeof fh.createWritable === 'function') {
        const w = await fh.createWritable();
        await w.write(data);
        await w.close();
      } else if (typeof fh.createSyncAccessHandle === 'function') {
        const raw = new Uint8Array(await data.arrayBuffer());
        const ah = await fh.createSyncAccessHandle();
        try {
          ah.truncate(0);
          ah.write(raw, {at: 0});
          ah.flush();
        } finally {
          ah.close();
        }
      } else {
        return false;
      }
      const mfh = await this.#dir.getFileHandle(metaName, {create: true});
      const metaBytes = new TextEncoder().encode(JSON.stringify({
        ...meta,
        snapFile: snapName,
        size: data.size,
        installedAt: Date.now(),
      }));
      if (typeof mfh.createWritable === 'function') {
        const mw = await mfh.createWritable();
        await mw.write(metaBytes);
        await mw.close();
      } else if (typeof mfh.createSyncAccessHandle === 'function') {
        const mah = await mfh.createSyncAccessHandle();
        try {
          mah.truncate(0);
          mah.write(metaBytes, {at: 0});
          mah.flush();
        } finally {
          mah.close();
        }
      }
      // Best-effort cleanup of the previous snapshot; if another tab holds a read-only
      // SyncAccessHandle to it, OPFS rejects removal without disturbing that tab.
      if (prevSnapName && prevSnapName !== snapName) {
        await this.#dir.removeEntry(prevSnapName).catch(() => {});
      }
      return true;
    } catch {
      await this.#dir.removeEntry(snapName).catch(() => {});
      return false;
    }
  }

  async clearWarmSnapshot(appKey) {
    if (!this.#dir || !appKey) return;
    const meta = await this.getWarmMeta(appKey);
    if (meta && typeof meta.snapFile === 'string' && meta.snapFile) {
      await this.#dir.removeEntry(meta.snapFile).catch(() => {});
    }
    await this.#dir.removeEntry(this.#snapName(appKey)).catch(() => {});
    await this.#dir.removeEntry(this.#metaName(appKey)).catch(() => {});
  }

  // Runs the full Install pipeline:
  //   Stage 1: Deep AOT consolidation (Tier-1 drain + forced Tier-2 Super-Module)
  //   Stage 2: Capture warm process snapshot (non-destructive; falls back to AOT-only if unsupported)
  //   Stage 3: Persist warm snapshot into OPFS for ~2-3s instant-boot on next launch
  async install({appKey, drainAot, captureSnapshot, getAotStats, onProgress}) {
    if (this.#installing) return {ok: false, reason: 'already installing'};
    this.#installing = true;
    const began = performance.now();
    const emit = (phase, pct, detail, extra = {}) => onProgress?.({phase, pct, detail, ...extra});
    try {
      emit('aot', 10, 'Compiling hot regions & Tier-2 Super-Modules into OPFS…');
      if (typeof drainAot === 'function') {
        await drainAot(info => {
          const pct = Math.min(48, 12 + Math.round((info?.done ?? 0) * 36));
          emit('aot', pct, info?.detail || 'Optimizing AOT modules…');
        });
      }
      const aotStats = getAotStats?.() || {};
      emit('snapshot', 55, 'Capturing warm process snapshot…');
      let snap = null;
      let snapError = '';
      if (typeof captureSnapshot === 'function') {
        try {
          snap = await captureSnapshot();
        } catch (err) {
          console.warn('[AppInstaller] captureSnapshot failed:', err);
          const frames = typeof err?.stack === 'string'
            ? err.stack.split('\n').slice(1, 4).map(s => s.trim()).join(' <- ')
            : '';
          snapError = (err?.message || String(err)) + (frames ? ` [${frames}]` : '');
        }
      }
      let snapSaved = false;
      let snapSize = 0;
      if (snap?.blob && snap.size > 0) {
        snapSize = snap.size;
        const mib = (snapSize / 1048576).toFixed(1);
        emit('persist', 80, `Writing warm snapshot (${mib} MiB) to OPFS…`);
        snapSaved = await this.saveWarmSnapshot(appKey, snap.blob, {
          aotBuilt: aotStats.built || 0,
          superBuilt: aotStats.superBuilt || 0,
        });
      }
      const ms = Math.round(performance.now() - began);
      const summary = snapSaved
        ? `Installed! AOT + warm snapshot (${(snapSize / 1048576).toFixed(1)} MiB) saved to OPFS in ${(ms / 1000).toFixed(1)}s.`
        : `AOT optimized & saved to OPFS (${(ms / 1000).toFixed(1)}s)${snapError ? ` (warm snapshot skipped: ${snapError})` : ''}.`;
      emit('done', 100, summary, {snapSaved, snapSize, ms, aotOnly: !snapSaved});
      return {ok: true, snapSaved, snapSize, ms, snapError};
    } catch (err) {
      const msg = err?.message || String(err);
      emit('error', 0, `Install failed: ${msg}`);
      return {ok: false, reason: msg};
    } finally {
      this.#installing = false;
    }
  }
}
