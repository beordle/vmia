// WebRTC DataChannel Post-Copy Live Migration (VMIAPC01) transport for browsers.
// Speaks the exact same VMIAPC01 wire protocol as core/snapshot/postcopy.{h,c} and postcopy.mjs,
// transferring snapshot headers eagerly and demand-paging cold 64 KiB memory chunks P2P over
// RTCDataChannel with zero server bandwidth or cloud storage cost.

const MAGIC = new TextEncoder().encode('VMIAPC01');
const OP_FETCH = 1;
const OP_DONE = 2;
const CHUNK_SIZE = 16384; // Safe cross-browser RTCDataChannel SCTP message size
const DEFAULT_HEAD = 65536; // 64 KiB eager head so cold pages demand-fault over P2P

export const DEFAULT_STUN_SERVERS = [
  'stun:stun.qq.com:3478',
  'stun:stun.miwifi.com:3478',
  'stun:stun.cloudflare.com:3478',
];

function writeLe64(buf, offset, val) {
  new DataView(buf.buffer, buf.byteOffset + offset, 8).setBigUint64(0, BigInt(val), true);
}

function readLe64(buf, offset) {
  return new DataView(buf.buffer, buf.byteOffset + offset, 8).getBigUint64(0, true);
}

function startTrickleIce(pc, signalBase, room, localSlot, remoteSlot, onLog) {
  pc.addEventListener('icecandidate', ev => {
    if (!ev.candidate) { onLog?.(`${localSlot}: gathering complete`); return; }
    onLog?.(`${localSlot} cand: ${ev.candidate.candidate}`);
    fetch(`${signalBase}/${encodeURIComponent(room)}/${localSlot}`, {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(ev.candidate),
    }).catch(() => {});
  });
  pc.addEventListener('iceconnectionstatechange', () => {
    onLog?.(`${localSlot} iceState=${pc.iceConnectionState}`);
  });
  let seen = 0;
  let stopped = false;
  (async () => {
    while (!stopped && pc.connectionState !== 'connected' && pc.connectionState !== 'closed') {
      try {
        const res = await fetch(`${signalBase}/${encodeURIComponent(room)}/${remoteSlot}`);
        if (res.ok) {
          const list = await res.json();
          while (seen < list.length) {
            const cand = list[seen++];
            if (pc.remoteDescription) {
              try { await pc.addIceCandidate(cand); } catch (e) { onLog?.(`${localSlot} addIce err: ${e.message}`); }
            } else {
              seen--;
              break;
            }
          }
        }
      } catch {}
      await new Promise(r => setTimeout(r, 100));
    }
  })();
  return () => { stopped = true; };
}

async function sendChunked(dc, bytes) {
  for (let off = 0; off < bytes.byteLength; off += CHUNK_SIZE) {
    while (dc.bufferedAmount > 4 * 1024 * 1024) {
      await new Promise(r => setTimeout(r, 4));
    }
    dc.send(bytes.subarray(off, Math.min(off + CHUNK_SIZE, bytes.byteLength)));
  }
}

async function pollSignal(url, timeoutMs = 30000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    const res = await fetch(url);
    if (res.status === 200) return await res.json();
    await new Promise(r => setTimeout(r, 120));
  }
  throw new Error(`WebRTC signaling timeout waiting for ${url}`);
}

async function inspectIcePair(pc) {
  try {
    const stats = await pc.getStats();
    let activePair = null;
    for (const r of stats.values()) {
      if (r.type === 'candidate-pair' && (r.selected || r.state === 'succeeded')) {
        activePair = r;
        if (r.selected) break;
      }
    }
    if (!activePair) return 'p2p';
    const local = stats.get(activePair.localCandidateId);
    const remote = stats.get(activePair.remoteCandidateId);
    return `${local?.candidateType || 'local'}<->${remote?.candidateType || 'remote'}`;
  } catch {
    return 'p2p';
  }
}

// Source browser side: serves `snapshotBytes` over WebRTC RTCDataChannel using VMIAPC01.
// Returns `{ pc, room, ready, stats, close }`.
export async function servePostCopyWebRTC(snapshotBytes, {
  room,
  signalBase = '/signal',
  stunServers = DEFAULT_STUN_SERVERS,
  headBytes = DEFAULT_HEAD,
  onProgress = null,
} = {}) {
  const pc = new RTCPeerConnection({iceServers: stunServers.length ? [{urls: stunServers}] : []});
  const dc = pc.createDataChannel('vmiapc01', {ordered: true});
  dc.binaryType = 'arraybuffer';

  const total = snapshotBytes.byteLength;
  const headLen = Math.min(total, headBytes || DEFAULT_HEAD);
  let fetchOps = 0;
  let fetchBytes = 0;
  let iceType = 'connecting';

  let pending = new Uint8Array(0);
  let sendChain = Promise.resolve();

  const appendBytes = (a, b) => {
    if (!a.byteLength) return b;
    const out = new Uint8Array(a.byteLength + b.byteLength);
    out.set(a, 0);
    out.set(b, a.byteLength);
    return out;
  };

  let resolveDone;
  const done = new Promise(r => { resolveDone = r; });

  dc.onopen = () => {
    inspectIcePair(pc).then(t => { iceType = t; onProgress?.({stage: 'connected', iceType, fetchOps, fetchBytes}); });
    const hdr = new Uint8Array(24);
    hdr.set(MAGIC, 0);
    writeLe64(hdr, 8, total);
    writeLe64(hdr, 16, headLen);
    sendChain = sendChain.then(async () => {
      await sendChunked(dc, hdr);
      if (headLen > 0) await sendChunked(dc, snapshotBytes.subarray(0, headLen));
      onProgress?.({stage: 'head_sent', total, headLen, iceType, fetchOps, fetchBytes});
    });
  };

  dc.onmessage = ev => {
    const chunk = new Uint8Array(ev.data);
    pending = appendBytes(pending, chunk);
    while (pending.byteLength >= 1) {
      const op = pending[0];
      if (op === OP_DONE) {
        pending = pending.subarray(1);
        sendChain = sendChain.then(() => {
          dc.send(new Uint8Array([0]));
          resolveDone({fetchOps, fetchBytes, iceType});
        });
        return;
      }
      if (op !== OP_FETCH) {
        dc.close();
        resolveDone({fetchOps, fetchBytes, iceType});
        return;
      }
      if (pending.byteLength < 17) return;
      const offset = Number(readLe64(pending, 1));
      const length = Number(readLe64(pending, 9));
      pending = pending.subarray(17);
      sendChain = sendChain.then(async () => {
        const rep = new Uint8Array(9);
        if (offset > total || length > total - offset) {
          rep[0] = 22; // EINVAL
          writeLe64(rep, 1, 0);
          dc.send(rep);
        } else {
          rep[0] = 0;
          writeLe64(rep, 1, length);
          dc.send(rep);
          if (length > 0) await sendChunked(dc, snapshotBytes.subarray(offset, offset + length));
          fetchOps++;
          fetchBytes += length;
          onProgress?.({stage: 'fetch', fetchOps, fetchBytes, iceType});
        }
      });
    }
  };

  const stopIce = startTrickleIce(pc, signalBase, room, 'ice-src', 'ice-dst', msg => onProgress?.({stage: 'log', msg}));
  await pc.setLocalDescription(await pc.createOffer());

  const offerRes = await fetch(`${signalBase}/${encodeURIComponent(room)}/offer`, {
    method: 'PUT',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify(pc.localDescription),
  });
  if (!offerRes.ok) throw new Error(`signaling PUT offer failed: HTTP ${offerRes.status}`);
  onProgress?.({stage: 'waiting_peer', room});

  const answer = await pollSignal(`${signalBase}/${encodeURIComponent(room)}/answer`);
  await pc.setRemoteDescription(answer);

  return {
    pc,
    room,
    done,
    stats: () => ({fetchOps, fetchBytes, iceType, total, headLen}),
    close: () => { stopIce(); try { dc.close(); } catch {} try { pc.close(); } catch {} },
  };
}

// Target browser side: joins `room` via signaling, establishes WebRTC RTCDataChannel, receives
// VMIAPC01 eager head, and returns `{ size, headSize, readRange, finish, stats, attachPort }`.
export async function connectPostCopyWebRTC({
  room,
  signalBase = '/signal',
  stunServers = DEFAULT_STUN_SERVERS,
  onProgress = null,
} = {}) {
  const offer = await pollSignal(`${signalBase}/${encodeURIComponent(room)}/offer`);
  const pc = new RTCPeerConnection({iceServers: stunServers.length ? [{urls: stunServers}] : []});

  const chunks = [];
  let buffered = 0;
  let waiter = null;
  let closed = false;

  const dcPromise = new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('WebRTC DataChannel timeout')), 20000);
    pc.ondatachannel = ev => {
      clearTimeout(timer);
      const ch = ev.channel;
      ch.binaryType = 'arraybuffer';
      // Attach message/close listeners immediately before any await so the eager VMIAPC01 header
      // sent on source dc.onopen can never be dropped.
      ch.addEventListener('message', e => {
        const arr = new Uint8Array(e.data);
        chunks.push(arr);
        buffered += arr.byteLength;
        if (waiter) { const w = waiter; waiter = null; w(); }
      });
      ch.addEventListener('close', () => { closed = true; if (waiter) { const w = waiter; waiter = null; w(); } });
      ch.addEventListener('error', () => { closed = true; if (waiter) { const w = waiter; waiter = null; w(); } });
      resolve(ch);
    };
  });

  const stopIce = startTrickleIce(pc, signalBase, room, 'ice-dst', 'ice-src', msg => onProgress?.({stage: 'log', msg}));
  await pc.setRemoteDescription(offer);
  await pc.setLocalDescription(await pc.createAnswer());

  const ansRes = await fetch(`${signalBase}/${encodeURIComponent(room)}/answer`, {
    method: 'PUT',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify(pc.localDescription),
  });
  if (!ansRes.ok) throw new Error(`signaling PUT answer failed: HTTP ${ansRes.status}`);

  const dc = await dcPromise;
  stopIce();
  if (dc.readyState !== 'open') {
    await new Promise((res, rej) => {
      dc.addEventListener('open', res, {once: true});
      dc.addEventListener('error', () => rej(new Error('WebRTC DataChannel open error')), {once: true});
    });
  }
  const iceType = await inspectIcePair(pc);
  onProgress?.({stage: 'connected', iceType});

  async function readExact(n) {
    while (buffered < n) {
      if (closed) throw new Error('WebRTC DataChannel closed');
      await new Promise(res => { waiter = res; });
    }
    const out = new Uint8Array(n);
    let copied = 0;
    while (copied < n) {
      const first = chunks[0];
      const take = Math.min(n - copied, first.byteLength);
      out.set(first.subarray(0, take), copied);
      copied += take;
      buffered -= take;
      if (take === first.byteLength) chunks.shift();
      else chunks[0] = first.subarray(take);
    }
    return out;
  }

  const hdr = await readExact(24);
  for (let i = 0; i < 8; ++i) {
    if (hdr[i] !== MAGIC[i]) throw new Error('bad VMIAPC01 WebRTC magic');
  }
  const totalSize = Number(readLe64(hdr, 8));
  const headSize = Number(readLe64(hdr, 16));
  const head = headSize > 0 ? await readExact(headSize) : new Uint8Array(0);
  onProgress?.({stage: 'head_received', totalSize, headSize, iceType});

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
      dc.send(req);
      const rep = await readExact(9);
      if (rep[0] !== 0) throw new Error(`WebRTC postcopy fetch errno=${rep[0]}`);
      const actual = Number(readLe64(rep, 1));
      const data = actual > 0 ? await readExact(actual) : new Uint8Array(0);
      fetchOps++;
      fetchBytes += actual;
      onProgress?.({stage: 'fetch', fetchOps, fetchBytes, iceType});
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
      dc.send(new Uint8Array([OP_DONE]));
      await readExact(1);
    } catch {}
    try { dc.close(); } catch {}
    try { pc.close(); } catch {}
  }

  // Bridge readRange requests from a Web Worker (which cannot instantiate RTCPeerConnection)
  // over a MessagePort.
  function attachPort(port) {
    port.onmessage = async ({data}) => {
      if (data.type === 'read') {
        try {
          const bytes = await readRange(data.offset, data.length);
          const copy = new Uint8Array(bytes);
          port.postMessage({id: data.id, ok: true, bytes: copy}, [copy.buffer]);
        } catch (err) {
          port.postMessage({id: data.id, ok: false, error: err.message || String(err)});
        }
      } else if (data.type === 'finish') {
        await finish();
      }
    };
  }

  return {
    size: totalSize,
    headSize,
    iceType,
    readRange,
    finish,
    attachPort,
    stats: () => ({fetchOps, fetchBytes, iceType, totalSize, headSize}),
  };
}
