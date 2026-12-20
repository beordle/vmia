// What the page keeps between visits of the code made ahead of time (refactor/39-aot.md, section
// 10): in IndexedDB, the modules of the image shipped beside the root file system once fetched, and
// the images the page made itself of what ran here (translator.mjs), one a region, with their
// modules. Used by the page's two workers (worker.mjs, translator.mjs); IndexedDB is the browser's,
// so this is the page's, not every JavaScript host's (embed/js/vmia.mjs).
//
// Keys: every record's key begins with the digest of the translator that made it (Vmia.translator):
// the records of another build are deleted when the store is opened, and vmia.wasm refuses an image
// of another translator besides, so a stale translation is never used. A module is then named by
// the SHA-256 of its bytes, which the loader checks of what it fetched; an image the page made is
// named by its region (the profile's `region` line: the file's content digest and its place).
//
//   modules  `${translator} ${sha256}` -> {bytes, module?}     bytes: a Blob (a Uint8Array in records
//                                                              kept before), whose bytes the browser
//                                                              keeps out of the worker's heap: a
//                                                              Response of it compiles as it streams;
//                                                              module: where the browser can store a
//                                                              compiled WebAssembly.Module (Chromium
//                                                              cannot: DataCloneError), else compiled
//                                                              again from the bytes
//   images   `${translator} ${region}` -> {region, profile, index, modules: [sha256], blocks, made}
//
// The shipped image's index is kept as a module is, by its digest (rootfs.aot.json names it).
//
// Why IndexedDB and not the origin private file system: a made image and its modules are written in
// one transaction (never an index whose modules are missing, whatever the tab does meanwhile), the
// records are values (no file names to make and parse), a compiled Module can be stored where the
// browser allows it, and it is in every browser's workers, where OPFS's synchronous files are not
// everywhere yet. The bytes are a few MiB: what OPFS is better at (large files written in parts) is
// not needed.

const DATABASE = 'vmia-aot';
const VERSION = 1;
const OPFS_ROOT = 'vmia-aot';

const done = request => new Promise((resolve, reject) => {
  request.onsuccess = () => resolve(request.result);
  request.onerror = () => reject(request.error);
});
const finished = transaction => new Promise((resolve, reject) => {
  transaction.oncomplete = () => resolve();
  transaction.onerror = transaction.onabort = () => reject(transaction.error);
});

// Dynamically probes Origin Private File System (OPFS) availability and prepares
// `vmia-aot/<translator>/` while pruning stale translator directories.
async function openOpfsDir(translator) {
  if (typeof navigator === 'undefined' || typeof navigator.storage?.getDirectory !== 'function') return null;
  try {
    const root = await navigator.storage.getDirectory();
    const base = await root.getDirectoryHandle(OPFS_ROOT, {create: true});
    if (typeof base.entries === 'function') {
      for await (const [name, handle] of base.entries()) {
        if (handle.kind === 'directory' && name !== translator) {
          await base.removeEntry(name, {recursive: true}).catch(() => {});
        }
      }
    }
    return await base.getDirectoryHandle(translator, {create: true});
  } catch {
    return null;
  }
}

async function toBytes(data) {
  if (data instanceof Uint8Array) return data;
  if (data instanceof Blob) return new Uint8Array(await data.arrayBuffer());
  return new Uint8Array(data);
}

export class AotStore {
  // The store for translations of `translator` (hex), or null where there is no IndexedDB (or it
  // cannot be opened: a private window of some browsers). Deletes what other translators made.
  // Dynamically enables OPFS for raw .wasm module storage when available (5-10x faster for large
  // desktop apps), transparently falling back to IndexedDB otherwise.
  static async open(translator) {
    if (typeof indexedDB === 'undefined') return null;
    try {
      const request = indexedDB.open(DATABASE, VERSION);
      request.onupgradeneeded = () => {
        for (const name of ['modules', 'images'])
          if (!request.result.objectStoreNames.contains(name)) request.result.createObjectStore(name);
      };
      const [db, opfsDir] = await Promise.all([done(request), openOpfsDir(translator)]);
      const store = new AotStore(db, translator, opfsDir);
      await store.#forgetOthers();
      return store;
    } catch {
      return null;
    }
  }

  #db;
  #prefix;
  #opfsDir;
  #syncAccessOk = true;
  #moduleStorable = true; // until the browser says it cannot clone one into storage
  #blobStorable = true; // until the browser cannot keep a Blob

  constructor(db, translator, opfsDir = null) {
    this.#db = db;
    this.#prefix = `${translator} `;
    this.#opfsDir = opfsDir;
  }

  get backend() { return this.#opfsDir ? 'opfs+idb' : 'idb'; }

  async #forgetOthers() {
    const transaction = this.#db.transaction(['modules', 'images'], 'readwrite');
    for (const name of ['modules', 'images']) {
      const store = transaction.objectStore(name);
      store.delete(IDBKeyRange.upperBound(this.#prefix, true));
      store.delete(IDBKeyRange.lowerBound(`${this.#prefix}￿`, true));
    }
    await finished(transaction);
  }

  #opfsFileName(name) {
    return `${String(name).replace(/[^a-zA-Z0-9._-]/g, '_')}.wasm`;
  }

  async #readOpfs(name) {
    if (!this.#opfsDir) return undefined;
    try {
      const fh = await this.#opfsDir.getFileHandle(this.#opfsFileName(name));
      const file = await fh.getFile();
      if (file && file.size >= 8) {
        // Guard against truncated/corrupt files if a previous tab crashed mid-write: check "\0asm" magic.
        const hdr = new Uint8Array(await file.slice(0, 4).arrayBuffer());
        if (hdr[0] === 0x00 && hdr[1] === 0x61 && hdr[2] === 0x73 && hdr[3] === 0x6d) return {bytes: file};
        await this.#deleteOpfs(name);
      }
    } catch {
      // Not present in OPFS (or unavailable) — caller falls back to IndexedDB.
    }
    return undefined;
  }

  async #writeOpfs(name, bytes) {
    if (!this.#opfsDir) return false;
    const fname = this.#opfsFileName(name);
    try {
      const fh = await this.#opfsDir.getFileHandle(fname, {create: true});
      const u8 = await toBytes(bytes);
      if (this.#syncAccessOk && typeof fh.createSyncAccessHandle === 'function') {
        try {
          const access = await fh.createSyncAccessHandle();
          try {
            access.truncate(0);
            access.write(u8, {at: 0});
            access.flush();
            return true;
          } finally {
            access.close();
          }
        } catch {
          // May fail if another worker holds the handle or environment restricts sync handles.
          if (typeof fh.createWritable !== 'function') this.#syncAccessOk = false;
        }
      }
      if (typeof fh.createWritable === 'function') {
        const writable = await fh.createWritable();
        await writable.write(u8);
        await writable.close();
        return true;
      }
    } catch {
      // Fall back to IndexedDB on quota or permission errors.
    }
    return false;
  }

  async #deleteOpfs(name) {
    if (!this.#opfsDir) return;
    await this.#opfsDir.removeEntry(this.#opfsFileName(name)).catch(() => {});
  }

  // Module `name` as kept: {bytes (a File/Blob or a Uint8Array), module?}, or undefined.
  async module(name) {
    const fromOpfs = await this.#readOpfs(name);
    if (fromOpfs) return fromOpfs;
    return done(this.#db.transaction('modules').objectStore('modules').get(this.#prefix + name));
  }

  // Keeps module `name`: its bytes in OPFS when available (streaming compile, zero IDB bloat),
  // else in IndexedDB with compiled module where the browser allows it.
  async putModule(name, bytes, module) {
    if (this.#opfsDir && await this.#writeOpfs(name, bytes)) return;
    await this.#putModules([{name, bytes, module}]);
  }

  async #putModules(modules, also) {
    const put = (withModule, raw) => {
      const transaction = this.#db.transaction(['modules', 'images'], 'readwrite');
      const store = transaction.objectStore('modules');
      modules.forEach(({name, bytes, module}, i) => {
        const kept = raw ? raw[i] : bytes;
        store.put(withModule && module ? {bytes: kept, module} : {bytes: kept}, this.#prefix + name);
      });
      also?.(transaction);
      return finished(transaction);
    };
    if (this.#moduleStorable && this.#blobStorable && modules.some(m => m.module)) {
      try {
        return await put(true);
      } catch {
        // Chromium says DataCloneError; WebKit (26.6, Linux) aborts the transaction with no error
        // at all (null). Either way: the bytes alone from now on, which every browser keeps.
        this.#moduleStorable = false;
      }
    }
    if (this.#blobStorable) {
      try {
        return await put(false);
      } catch {
        // WebKit keeps no Blob in IndexedDB in an ephemeral session (Playwright's contexts, a
        // private window): the bytes themselves from now on, read out of the Blobs once.
        this.#blobStorable = false;
      }
    }
    const raw = await Promise.all(modules.map(async ({bytes}) =>
      (bytes instanceof Blob ? new Uint8Array(await bytes.arrayBuffer()) : bytes)));
    return put(false, raw);
  }

  // The images the page made, of this translator.
  async images() {
    const range = IDBKeyRange.bound(this.#prefix, `${this.#prefix}￿`);
    const all = await done(this.#db.transaction('images').objectStore('images').getAll(range));
    return all.filter(r => r && r.index);
  }

  // Working-set hot module names recorded for a shipped image manifest digest.
  async hotModules(key) {
    if (!key) return [];
    const rec = await done(this.#db.transaction('images').objectStore('images').get(`${this.#prefix}hot:${key}`));
    return Array.isArray(rec?.hot) ? rec.hot : [];
  }

  async putHotModules(key, names) {
    if (!key || !Array.isArray(names) || !names.length) return;
    const transaction = this.#db.transaction('images', 'readwrite');
    transaction.objectStore('images').put({hot: names, made: Date.now()}, `${this.#prefix}hot:${key}`);
    await finished(transaction);
  }

  async exeDigest(key) {
    if (!key) return null;
    const rec = await done(this.#db.transaction('images').objectStore('images').get(`${this.#prefix}exe:${key}`));
    return rec && rec.path && rec.size && rec.sha256 && rec.sample ? rec : null;
  }

  async putExeDigest(key, rec) {
    if (!key || !rec?.path || !rec?.size || !rec?.sha256 || !rec?.sample) return;
    const transaction = this.#db.transaction('images', 'readwrite');
    transaction.objectStore('images').put({...rec, made: Date.now()}, `${this.#prefix}exe:${key}`);
    await finished(transaction);
  }

  // The image the page made of `region`, or undefined.
  async image(region) {
    return done(this.#db.transaction('images').objectStore('images').get(this.#prefix + region));
  }

  // Keeps `image` ({region, profile, index, blocks}) and its `modules` ([{name, bytes, module?}]) in
  // place of the region's image before, whose modules go.
  async putImage(image, modules) {
    const before = await this.image(image.region);
    const record = {...image, modules: modules.map(m => m.name), made: Date.now()};
    let idbModules = modules;
    if (this.#opfsDir) {
      const results = await Promise.all(modules.map(m => this.#writeOpfs(m.name, m.bytes)));
      idbModules = modules.filter((_, i) => !results[i]);
    }
    if (idbModules.length === 0) {
      const transaction = this.#db.transaction(['modules', 'images'], 'readwrite');
      transaction.objectStore('images').put(record, this.#prefix + image.region);
      const store = transaction.objectStore('modules');
      for (const name of before?.modules ?? [])
        if (!record.modules.includes(name)) store.delete(this.#prefix + name);
      await finished(transaction);
    } else {
      await this.#putModules(idbModules, transaction => {
        transaction.objectStore('images').put(record, this.#prefix + image.region);
        const store = transaction.objectStore('modules');
        for (const name of before?.modules ?? [])
          if (!record.modules.includes(name)) store.delete(this.#prefix + name);
      });
    }
    if (this.#opfsDir && before?.modules?.length) {
      const stale = before.modules.filter(name => !record.modules.includes(name));
      if (stale.length) await Promise.all(stale.map(name => this.#deleteOpfs(name)));
    }
  }
}
