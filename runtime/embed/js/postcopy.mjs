// Post-copy live migration (VMIAPC01) adapter for JavaScript / Node / Wasm (src and dst).
// Speaks the exact same binary wire format as core/snapshot/postcopy.{h,c}, allowing live
// post-copy migration in every direction:
//   - Native (macOS / Linux / Windows) <-> Wasm (Node / Browser)
//   - Wasm <-> Wasm

const MAGIC = new TextEncoder().encode('VMIAPC01');
const OP_FETCH = 1;
const OP_DONE = 2;
const DEFAULT_HEAD = 512 * 1024;

function writeLe64(buf, offset, val) {
  const view = new DataView(buf.buffer, buf.byteOffset + offset, 8);
  view.setBigUint64(0, BigInt(val), true);
}

function readLe64(buf, offset) {
  const view = new DataView(buf.buffer, buf.byteOffset + offset, 8);
  return view.getBigUint64(0, true);
}

// Source side (Node TCP Page Server): serves `snapshotBytes` (Uint8Array) to one connecting target
// using VMIAPC01. Resolves `{ fetchOps, fetchBytes }` once the target sends OP_DONE or closes.
export async function servePostCopyTcp(snapshotBytes, { host = '127.0.0.1', port = 0, headBytes = DEFAULT_HEAD } = {}) {
  const net = await import('node:net');
  const total = snapshotBytes.byteLength;
  const headLen = Math.min(total, headBytes || DEFAULT_HEAD);
  let resolveDone, rejectDone;
  const done = new Promise((res, rej) => { resolveDone = res; rejectDone = rej; });
  let active = 0;
  let served = 0;
  let fetchOps = 0;
  let fetchBytes = 0;
  let idleTimer = null;

  function maybeFinish() {
    if (idleTimer) { clearTimeout(idleTimer); idleTimer = null; }
    if (active === 0 && served >= 1) {
      const grace = served >= 2 || fetchOps > 0 ? 150 : 1000;
      idleTimer = setTimeout(() => {
        if (active === 0) {
          server.close();
          resolveDone({ fetchOps, fetchBytes, served });
        }
      }, grace);
    }
  }

  const server = net.createServer((socket) => {
    if (idleTimer) { clearTimeout(idleTimer); idleTimer = null; }
    active++;
    let closed = false;
    const finishConn = () => {
      if (closed) return;
      closed = true;
      active--;
      served++;
      maybeFinish();
    };
    socket.setNoDelay(true);
    const hdr = new Uint8Array(24);
    hdr.set(MAGIC, 0);
    writeLe64(hdr, 8, total);
    writeLe64(hdr, 16, headLen);
    socket.write(hdr);
    if (headLen > 0) socket.write(snapshotBytes.subarray(0, headLen));

    let pending = Buffer.alloc(0);
    socket.on('data', (chunk) => {
      pending = pending.length ? Buffer.concat([pending, chunk]) : chunk;
      while (pending.length >= 1) {
        const op = pending[0];
        if (op === OP_DONE) {
          pending = pending.subarray(1);
          socket.end(Buffer.from([0]));
          finishConn();
          return;
        }
        if (op !== OP_FETCH) {
          socket.destroy();
          finishConn();
          return;
        }
        if (pending.length < 17) return;
        const offset = Number(readLe64(pending, 1));
        const length = Number(readLe64(pending, 9));
        pending = pending.subarray(17);
        const rep = new Uint8Array(9);
        if (offset > total || length > total - offset) {
          rep[0] = 22; // EINVAL
          writeLe64(rep, 1, 0);
          socket.write(rep);
        } else {
          rep[0] = 0;
          writeLe64(rep, 1, length);
          socket.write(rep);
          if (length > 0) socket.write(snapshotBytes.subarray(offset, offset + length));
          fetchOps++;
          fetchBytes += length;
        }
      }
    });
    socket.on('close', finishConn);
    socket.on('error', finishConn);
  });

  await new Promise((res, rej) => {
    server.once('error', rej);
    server.listen(port, host, () => res());
  });
  const addr = server.address();
  return { host: addr.address, port: addr.port, done, close: () => server.close() };
}

// Target side (Node synchronous TCP client using worker_threads + SharedArrayBuffer, or
// async client for Vmia.snapshotSourceAsync): connects to a VMIAPC01 Page Server (Native or Wasm),
// receives the eager head buffer immediately, and provides `async readRange(offset, length)` + `finish()`.
export async function connectPostCopyTcp(host, port) {
  const net = await import('node:net');
  const socket = net.createConnection({ host, port });
  socket.setNoDelay(true);
  await new Promise((res, rej) => {
    socket.once('connect', res);
    socket.once('error', rej);
  });

  let buf = Buffer.alloc(0);
  let waiter = null;
  let closed = false;
  let sockErr = null;

  socket.on('data', (chunk) => {
    buf = buf.length ? Buffer.concat([buf, chunk]) : chunk;
    if (waiter) {
      const w = waiter;
      waiter = null;
      w();
    }
  });
  socket.on('close', () => {
    closed = true;
    if (waiter) {
      const w = waiter;
      waiter = null;
      w();
    }
  });
  socket.on('error', (err) => {
    sockErr = err;
    closed = true;
    if (waiter) {
      const w = waiter;
      waiter = null;
      w();
    }
  });

  async function readExact(n) {
    while (buf.length < n) {
      if (closed) throw sockErr ?? new Error('postcopy server closed');
      await new Promise((res) => { waiter = res; });
    }
    const out = buf.subarray(0, n);
    buf = buf.subarray(n);
    return out;
  }

  const hdr = await readExact(24);
  for (let i = 0; i < 8; ++i) {
    if (hdr[i] !== MAGIC[i]) throw new Error('bad VMIAPC01 magic');
  }
  const totalSize = Number(readLe64(hdr, 8));
  const headSize = Number(readLe64(hdr, 16));
  const head = headSize > 0 ? new Uint8Array(await readExact(headSize)) : new Uint8Array(0);

  let fetchOps = 0;
  let fetchBytes = 0;
  let finished = false;
  let chain = Promise.resolve();

  function readRange(offset, length) {
    const off = Number(offset);
    const len = Number(length);
    if (off <= head.length && len <= head.length - off) {
      return Promise.resolve(head.subarray(off, off + len));
    }
    const task = chain.then(async () => {
      const req = new Uint8Array(17);
      req[0] = OP_FETCH;
      writeLe64(req, 1, off);
      writeLe64(req, 9, len);
      socket.write(req);
      const rep = await readExact(9);
      if (rep[0] !== 0) throw new Error(`postcopy fetch failed errno=${rep[0]}`);
      const actual = Number(readLe64(rep, 1));
      const data = actual > 0 ? new Uint8Array(await readExact(actual)) : new Uint8Array(0);
      fetchOps++;
      fetchBytes += actual;
      return data;
    });
    chain = task.catch(() => {});
    return task;
  }

  async function finish() {
    if (finished) return;
    finished = true;
    try {
      await chain;
      socket.write(Buffer.from([OP_DONE]));
      await readExact(1);
    } catch {}
    socket.end();
  }

  return {
    size: totalSize,
    headSize,
    readRange,
    finish,
    stats: () => ({ fetchOps, fetchBytes }),
  };
}

// Browser & Node WebSocket VMIAPC01 client: connects to a WebSocket Post-copy bridge
// (e.g. `ws://127.0.0.1:8090/postcopy?target=127.0.0.1:19421` served by serve.mjs), receives the
// eager head immediately, and returns `{ size, headSize, readRange, finish, stats }` for
// `Vmia.snapshotSourceAsync()`.
export async function connectPostCopyWs(wsUrl) {
  const ws = new WebSocket(wsUrl);
  ws.binaryType = 'arraybuffer';
  await new Promise((res, rej) => {
    ws.addEventListener('open', () => res(), { once: true });
    ws.addEventListener('error', () => rej(new Error(`postcopy ws error: ${wsUrl}`)), { once: true });
  });

  let chunks = [];
  let buffered = 0;
  let waiter = null;
  let closed = false;

  ws.addEventListener('message', (ev) => {
    const arr = new Uint8Array(ev.data);
    chunks.push(arr);
    buffered += arr.byteLength;
    if (waiter) { const w = waiter; waiter = null; w(); }
  });
  ws.addEventListener('close', () => {
    closed = true;
    if (waiter) { const w = waiter; waiter = null; w(); }
  });
  ws.addEventListener('error', () => {
    closed = true;
    if (waiter) { const w = waiter; waiter = null; w(); }
  });

  async function readExact(n) {
    while (buffered < n) {
      if (closed) throw new Error('postcopy ws closed');
      await new Promise((res) => { waiter = res; });
    }
    const out = new Uint8Array(n);
    let copied = 0;
    while (copied < n) {
      const head = chunks[0];
      const take = Math.min(n - copied, head.byteLength);
      out.set(head.subarray(0, take), copied);
      copied += take;
      buffered -= take;
      if (take === head.byteLength) chunks.shift();
      else chunks[0] = head.subarray(take);
    }
    return out;
  }

  const hdr = await readExact(24);
  for (let i = 0; i < 8; ++i) {
    if (hdr[i] !== MAGIC[i]) throw new Error('bad VMIAPC01 ws magic');
  }
  const totalSize = Number(readLe64(hdr, 8));
  const headSize = Number(readLe64(hdr, 16));
  const head = headSize > 0 ? await readExact(headSize) : new Uint8Array(0);

  let fetchOps = 0;
  let fetchBytes = 0;
  let finished = false;
  let chain = Promise.resolve();

  function readRange(offset, length) {
    const off = Number(offset);
    const len = Number(length);
    if (off <= head.length && len <= head.length - off) {
      return Promise.resolve(head.subarray(off, off + len));
    }
    const task = chain.then(async () => {
      const req = new Uint8Array(17);
      req[0] = OP_FETCH;
      writeLe64(req, 1, off);
      writeLe64(req, 9, len);
      ws.send(req);
      const rep = await readExact(9);
      if (rep[0] !== 0) throw new Error(`postcopy ws fetch failed errno=${rep[0]}`);
      const actual = Number(readLe64(rep, 1));
      const data = actual > 0 ? await readExact(actual) : new Uint8Array(0);
      fetchOps++;
      fetchBytes += actual;
      return data;
    });
    chain = task.catch(() => {});
    return task;
  }

  async function finish() {
    if (finished) return;
    finished = true;
    try {
      await chain;
      ws.send(new Uint8Array([OP_DONE]));
      await readExact(1);
    } catch {}
    ws.close();
  }

  return {
    size: totalSize,
    headSize,
    readRange,
    finish,
    stats: () => ({ fetchOps, fetchBytes }),
  };
}
