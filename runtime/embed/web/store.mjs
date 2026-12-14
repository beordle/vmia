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

const done = request => new Promise((resolve, reject) => {
  request.onsuccess = () => resolve(request.result);
  request.onerror = () => reject(request.error);
});
const finished = transaction => new Promise((resolve, reject) => {
  transaction.oncomplete = () => resolve();
  transaction.onerror = transaction.onabort = () => reject(transaction.error);
});

export class AotStore {
  // The store for translations of `translator` (hex), or null where there is no IndexedDB (or it
  // cannot be opened: a private window of some browsers). Deletes what other translators made.
  static async open(translator) {
    if (typeof indexedDB === 'undefined') return null;
    try {
      const request = indexedDB.open(DATABASE, VERSION);
      request.onupgradeneeded = () => {
        for (const name of ['modules', 'images'])
          if (!request.result.objectStoreNames.contains(name)) request.result.createObjectStore(name);
      };
      const store = new AotStore(await done(request), translator);
      await store.#forgetOthers();
      return store;
    } catch {
      return null;
    }
  }

  #db;
  #prefix;
  #moduleStorable = true; // until the browser says it cannot clone one into storage
  #blobStorable = true; // until the browser cannot keep a Blob

  constructor(db, translator) {
    this.#db = db;
    this.#prefix = `${translator} `;
  }

  async #forgetOthers() {
    const transaction = this.#db.transaction(['modules', 'images'], 'readwrite');
    for (const name of ['modules', 'images']) {
      const store = transaction.objectStore(name);
      store.delete(IDBKeyRange.upperBound(this.#prefix, true));
      store.delete(IDBKeyRange.lowerBound(`${this.#prefix}￿`, true));
    }
    await finished(transaction);
  }

  // Module `name` as kept: {bytes (a Blob or a Uint8Array), module?}, or undefined.
  async module(name) {
    return done(this.#db.transaction('modules').objectStore('modules').get(this.#prefix + name));
  }

  // Keeps module `name`: its bytes (a Blob), and the compiled module where the browser can store one.
  async putModule(name, bytes, module) {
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
    return done(this.#db.transaction('images').objectStore('images').getAll(range));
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
    await this.#putModules(modules, transaction => {
      transaction.objectStore('images').put(record, this.#prefix + image.region);
      const store = transaction.objectStore('modules');
      for (const name of before?.modules ?? [])
        if (!record.modules.includes(name)) store.delete(this.#prefix + name);
    });
  }
}
