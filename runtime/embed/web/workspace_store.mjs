// Browser 3-tier local CAS blob cache (OPFS -> IndexedDB -> Memory) + Transactional Workspace
// client (refactor/46-workspace-cloudfs.md).
//
// - Tier 1 (OPFS): Chrome/Safari/Firefox desktop & modern mobile
// - Tier 2 (IndexedDB): WeChat in-app browser & restricted WebViews
// - Tier 3 (Memory): Private browsing / zero-storage fallback
// LRU eviction never evicts pinnedDirty entries until unpin() is called after R2 commit.

export async function createLocalBlobCache({maxBytes = 512 * 1024 * 1024, dbName = 'vmia-cas-blobs'} = {}) {
  const pinned = new Set();
  const lru = new Map(); // key -> byteLength (insertion order = LRU)
  let totalBytes = 0;

  const evictIfNeeded = async delFn => {
    for (const [k, sz] of lru) {
      if (totalBytes <= maxBytes) break;
      if (pinned.has(k)) continue;
      lru.delete(k);
      totalBytes -= sz;
      try { await delFn(k); } catch {}
    }
  };

  // Tier 1: OPFS
  if (typeof navigator !== 'undefined' && navigator.storage?.getDirectory) {
    try {
      const root = await navigator.storage.getDirectory();
      const dir = await root.getDirectoryHandle('vmia-blobs', {create: true});
      const del = async key => { await dir.removeEntry(key); };
      return {
        tier: 'opfs',
        async get(key) {
          try {
            const fh = await dir.getFileHandle(key);
            const file = await fh.getFile();
            const buf = new Uint8Array(await file.arrayBuffer());
            if (lru.has(key)) { const s = lru.get(key); lru.delete(key); lru.set(key, s); }
            return buf;
          } catch { return null; }
        },
        async put(key, bytes, {pinnedDirty = false} = {}) {
          if (pinnedDirty) pinned.add(key);
          const fh = await dir.getFileHandle(key, {create: true});
          const w = await fh.createWritable();
          await w.write(bytes);
          await w.close();
          if (lru.has(key)) totalBytes -= lru.get(key);
          lru.delete(key);
          lru.set(key, bytes.byteLength);
          totalBytes += bytes.byteLength;
          await evictIfNeeded(del);
        },
        unpin(key) { pinned.delete(key); },
      };
    } catch {}
  }

  // Tier 2: IndexedDB (WeChat in-app browser compatible)
  if (typeof indexedDB !== 'undefined') {
    try {
      const db = await new Promise((resolve, reject) => {
        const req = indexedDB.open(dbName, 1);
        req.onupgradeneeded = () => req.result.createObjectStore('blobs');
        req.onsuccess = () => resolve(req.result);
        req.onerror = () => reject(req.error);
      });
      const del = key => new Promise(res => {
        const tx = db.transaction('blobs', 'readwrite');
        tx.objectStore('blobs').delete(key);
        tx.oncomplete = () => res();
        tx.onerror = () => res();
      });
      return {
        tier: 'indexeddb',
        get(key) {
          return new Promise(res => {
            const tx = db.transaction('blobs', 'readonly');
            const req = tx.objectStore('blobs').get(key);
            req.onsuccess = () => {
              const v = req.result ? new Uint8Array(req.result) : null;
              if (v && lru.has(key)) { const s = lru.get(key); lru.delete(key); lru.set(key, s); }
              res(v);
            };
            req.onerror = () => res(null);
          });
        },
        async put(key, bytes, {pinnedDirty = false} = {}) {
          if (pinnedDirty) pinned.add(key);
          await new Promise((res, rej) => {
            const tx = db.transaction('blobs', 'readwrite');
            tx.objectStore('blobs').put(bytes.slice().buffer, key);
            tx.oncomplete = () => res();
            tx.onerror = () => rej(tx.error);
          });
          if (lru.has(key)) totalBytes -= lru.get(key);
          lru.delete(key);
          lru.set(key, bytes.byteLength);
          totalBytes += bytes.byteLength;
          await evictIfNeeded(del);
        },
        unpin(key) { pinned.delete(key); },
      };
    } catch {}
  }

  // Tier 3: Memory fallback
  const mem = new Map();
  return {
    tier: 'memory',
    async get(key) { return mem.get(key) ?? null; },
    async put(key, bytes, {pinnedDirty = false} = {}) {
      if (pinnedDirty) pinned.add(key);
      if (lru.has(key)) totalBytes -= lru.get(key);
      mem.set(key, bytes.slice());
      lru.delete(key);
      lru.set(key, bytes.byteLength);
      totalBytes += bytes.byteLength;
      await evictIfNeeded(k => mem.delete(k));
    },
    unpin(key) { pinned.delete(key); },
  };
}

export async function saltedSha256Hex(salt, bytes) {
  const s = typeof salt === 'string' ? new TextEncoder().encode(salt) : salt;
  const buf = new Uint8Array(s.byteLength + 1 + bytes.byteLength);
  buf.set(s, 0);
  buf[s.byteLength] = 0;
  buf.set(bytes, s.byteLength + 1);
  const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', buf));
  return Array.from(digest, b => b.toString(16).padStart(2, '0')).join('');
}

export class WorkspaceClient {
  #apiBase;
  #cache;
  #salt;
  id;
  headRev = 0;
  leaseToken = '';
  headManifest = '';
  memoryBlob = '';

  constructor({apiBase = '/api', cache, salt = 'default', wsId = 'default'}) {
    this.#apiBase = apiBase.replace(/\/$/, '');
    this.#cache = cache;
    this.#salt = salt;
    this.id = wsId;
  }

  async open() {
    const res = await fetch(`${this.#apiBase}/ws/${encodeURIComponent(this.id)}/manifest`);
    if (!res.ok) throw new Error(`workspace open failed: HTTP ${res.status}`);
    const data = await res.json();
    this.headRev = data.head_rev;
    this.headManifest = data.head_manifest || '';
    this.memoryBlob = data.memory_blob || '';
    this.leaseToken = data.lease_token || '';
    return data;
  }

  async getBlob(key) {
    const cached = await this.#cache?.get(key);
    if (cached) return cached;
    const res = await fetch(`${this.#apiBase}/blobs/${key}`);
    if (!res.ok) throw new Error(`blob GET ${key} failed: HTTP ${res.status}`);
    const bytes = new Uint8Array(await res.arrayBuffer());
    await this.#cache?.put(key, bytes, {pinnedDirty: false});
    return bytes;
  }

  async putBlob(bytes) {
    const key = await saltedSha256Hex(this.#salt, bytes);
    await this.#cache?.put(key, bytes, {pinnedDirty: true});
    const res = await fetch(`${this.#apiBase}/blobs/${key}`, {method: 'PUT', body: bytes});
    if (!res.ok) throw new Error(`blob PUT ${key} failed: HTTP ${res.status}`);
    return key;
  }

  async blobsHave(keys) {
    if (!keys.length) return [];
    const res = await fetch(`${this.#apiBase}/blobs/have`, {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({keys}),
    });
    if (!res.ok) return keys.map(() => false);
    const data = await res.json();
    return Array.isArray(data.have) ? data.have : keys.map(() => false);
  }

  // Rsync-style resumable chunked commit: hashes all chunks, probes /api/blobs/have to skip
  // existing remote blobs, uploads only missing chunks with bounded concurrency + progress callback,
  // and atomically flips workspace head_rev only after all chunks succeed.
  async pushCommit(chunkList, manifestBytes, {memoryBlob = undefined, concurrency = 4, onProgress = null} = {}) {
    const items = [];
    let totalBytes = 0;
    for (const bytes of chunkList) {
      const key = await saltedSha256Hex(this.#salt, bytes);
      await this.#cache?.put(key, bytes, {pinnedDirty: true});
      items.push({key, bytes, uploaded: false});
      totalBytes += bytes.byteLength;
    }
    const have = await this.blobsHave(items.map(it => it.key));
    let uploadedBytes = 0, skipped = 0;
    for (let i = 0; i < items.length; ++i) {
      if (have[i]) {
        items[i].uploaded = true;
        uploadedBytes += items[i].bytes.byteLength;
        skipped++;
      }
    }
    onProgress?.({uploadedBytes, totalBytes, skipped, totalChunks: items.length});

    let nextIdx = 0;
    const worker = async () => {
      while (nextIdx < items.length) {
        const cur = items[nextIdx++];
        if (cur.uploaded) continue;
        const res = await fetch(`${this.#apiBase}/blobs/${cur.key}`, {method: 'PUT', body: cur.bytes});
        if (!res.ok) throw new Error(`blob PUT ${cur.key} failed: HTTP ${res.status}`);
        cur.uploaded = true;
        uploadedBytes += cur.bytes.byteLength;
        onProgress?.({uploadedBytes, totalBytes, skipped, totalChunks: items.length});
      }
    };
    const nWorkers = Math.max(1, Math.min(concurrency, items.length));
    await Promise.all(Array.from({length: nWorkers}, worker));

    const commitRes = await this.commit(manifestBytes, {memoryBlob});
    for (const it of items) this.#cache?.unpin(it.key);
    return {...commitRes, skipped, uploadedChunks: items.length - skipped, totalBytes};
  }

  // Two-phase atomic commit with automatic 409 Conflict branch fork.
  async commit(manifestBytes, {memoryBlob = undefined} = {}) {
    const manifestKey = await this.putBlob(manifestBytes);
    const body = {
      base_rev: this.headRev,
      lease_token: this.leaseToken,
      manifest_key: manifestKey,
      ...(memoryBlob !== undefined ? {memory_blob: memoryBlob} : {}),
    };
    const res = await fetch(`${this.#apiBase}/ws/${encodeURIComponent(this.id)}/manifest`, {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(body),
    });
    if (res.status === 409) {
      const forked = await this.fork({rev: this.headRev});
      this.id = forked.id;
      this.leaseToken = forked.lease_token;
      this.headRev = forked.head_rev;
      return {...(await this.commit(manifestBytes, {memoryBlob})), conflictForked: true};
    }
    if (!res.ok) throw new Error(`manifest commit failed: HTTP ${res.status}`);
    const data = await res.json();
    this.headRev = data.head_rev;
    this.headManifest = manifestKey;
    this.#cache?.unpin(manifestKey);
    return {conflictForked: false, headRev: this.headRev, manifestKey};
  }

  async fork({rev = undefined, includeMemory = false, newId = undefined} = {}) {
    const res = await fetch(`${this.#apiBase}/ws/${encodeURIComponent(this.id)}/fork`, {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({rev, include_memory: includeMemory, new_id: newId}),
    });
    if (!res.ok) throw new Error(`workspace fork failed: HTTP ${res.status}`);
    return await res.json();
  }

  async rollback(rev) {
    const res = await fetch(`${this.#apiBase}/ws/${encodeURIComponent(this.id)}/rollback`, {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({rev}),
    });
    if (!res.ok) throw new Error(`workspace rollback failed: HTTP ${res.status}`);
    const data = await res.json();
    this.headRev = data.head_rev;
    this.headManifest = data.head_manifest;
    return data;
  }
}
