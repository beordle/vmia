#!/usr/bin/env node
// A development server for the page (refactor/39-terminals.md, section 6), with nothing but Node:
// serves the directory runtime/tools/build_web.sh wrote, with the types a browser insists on
// (application/wasm for WebAssembly.compileStreaming, text/javascript for modules) and the headers
// that make the page cross-origin isolated (COOP and COEP), which SharedArrayBuffer needs; the page
// works without them too (--no-isolation shows it).
//
//   node runtime/embed/web/serve.mjs DIR [--port PORT] [--host HOST] [--no-isolation]
//
// Listens on 127.0.0.1:8080 by default. Only for development: it serves every file below DIR.
import {createServer} from 'node:http';
import {createConnection} from 'node:net';
import {createHash} from 'node:crypto';
import {createReadStream, mkdirSync, readdirSync, readFileSync, statSync, writeFileSync} from 'node:fs';
import {basename, extname, join, resolve, sep} from 'node:path';

const types = {
  '.html': 'text/html; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.wasm': 'application/wasm',
  '.json': 'application/json',
  '.txt': 'text/plain; charset=utf-8',
  '.png': 'image/png',
  '.svg': 'image/svg+xml',
  '.ico': 'image/x-icon',
};

const usage = 'usage: node serve.mjs DIR [--port PORT] [--host HOST] [--cos DIR] [--no-isolation]';
const args = process.argv.slice(2);
let root = null, cosDir = null, port = 8080, host = '127.0.0.1', isolation = true;
while (args.length) {
  const word = args.shift();
  if (word === '--port') port = Number(args.shift());
  else if (word === '--host') host = args.shift();
  else if (word === '--cos') cosDir = resolve(args.shift());
  else if (word === '--no-isolation') isolation = false;
  else if (!word.startsWith('-') && root === null) root = resolve(word);
  else root = undefined;
}
if (!root || !Number.isInteger(port) || !host) {
  process.stderr.write(`${usage}\n`);
  process.exit(2);
}
if (!cosDir) cosDir = join(root, 'cos');

const etagOf = (file, size, mtimeMs) => {
  if (size <= 16 * 1024 * 1024) {
    return `"${createHash('sha256').update(readFileSync(file)).digest('hex').slice(0, 32)}"`;
  }
  return `"${size.toString(16)}-${Math.floor(mtimeMs).toString(16)}"`;
};

const serveFileWithRange = (request, response, headers, file, stat, contentType) => {
  const etag = etagOf(file, stat.size, stat.mtimeMs);
  const baseHeaders = {
    ...headers,
    'Content-Type': contentType,
    'Accept-Ranges': 'bytes',
    'ETag': etag,
  };
  const ifMatch = request.headers['if-match'];
  if (ifMatch && ifMatch !== '*' && ifMatch !== etag) {
    response.writeHead(412, {...baseHeaders, 'Content-Type': 'text/plain; charset=utf-8'});
    return response.end('Precondition Failed\n');
  }
  const range = request.headers.range;
  if (range) {
    const m = /^bytes=(\d+)-(\d*)$/.exec(range.trim());
    if (!m) {
      response.writeHead(416, {...baseHeaders, 'Content-Range': `bytes */${stat.size}`});
      return response.end();
    }
    const start = Number(m[1]);
    const end = m[2] ? Math.min(Number(m[2]), stat.size - 1) : stat.size - 1;
    if (start > end || start >= stat.size) {
      response.writeHead(416, {...baseHeaders, 'Content-Range': `bytes */${stat.size}`});
      return response.end();
    }
    response.writeHead(206, {
      ...baseHeaders,
      'Content-Range': `bytes ${start}-${end}/${stat.size}`,
      'Content-Length': end - start + 1,
    });
    if (request.method === 'HEAD') return response.end();
    return createReadStream(file, {start, end}).pipe(response);
  }
  response.writeHead(200, {...baseHeaders, 'Content-Length': stat.size});
  if (request.method === 'HEAD') return response.end();
  return createReadStream(file).pipe(response);
};

const signalRooms = new Map(); // room -> { offer, answer, ts }

const server = createServer((request, response) => {
  const headers = {'Cache-Control': 'no-cache', 'X-Content-Type-Options': 'nosniff'};
  if (isolation) {
    headers['Cross-Origin-Opener-Policy'] = 'same-origin';
    headers['Cross-Origin-Embedder-Policy'] = 'require-corp';
    headers['Cross-Origin-Resource-Policy'] = 'same-origin';
  }
  const fail = (code, text) => {
    response.writeHead(code, {...headers, 'Content-Type': 'text/plain; charset=utf-8'});
    response.end(`${text}\n`);
  };
  let path;
  try {
    path = decodeURIComponent(new URL(request.url, 'http://host').pathname);
  } catch {
    return fail(400, 'bad path');
  }

  // Minimal WebRTC signaling endpoint: PUT/GET /signal/:room/(offer|answer|ice-src|ice-dst).
  const sigMatch = /^\/signal\/([A-Za-z0-9_-]{1,64})\/(offer|answer|ice-src|ice-dst)$/.exec(path);
  if (sigMatch) {
    const [, room, slot] = sigMatch;
    if (request.method === 'PUT' || request.method === 'POST') {
      const chunks = [];
      request.on('data', c => chunks.push(c));
      request.on('end', () => {
        const body = Buffer.concat(chunks).toString('utf8');
        let entry = signalRooms.get(room);
        if (!entry || slot === 'offer') entry = {offer: null, answer: null, 'ice-src': [], 'ice-dst': [], ts: Date.now()};
        if (slot === 'ice-src' || slot === 'ice-dst') entry[slot].push(JSON.parse(body));
        else entry[slot] = body;
        entry.ts = Date.now();
        signalRooms.set(room, entry);
        response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
        response.end(JSON.stringify({ok: true, room, slot}));
      });
      return;
    }
    if (request.method === 'GET') {
      const entry = signalRooms.get(room);
      if (slot === 'ice-src' || slot === 'ice-dst') {
        response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
        return response.end(JSON.stringify(entry ? entry[slot] : []));
      }
      if (!entry || !entry[slot]) {
        response.writeHead(204, headers);
        return response.end();
      }
      response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
      return response.end(entry[slot]);
    }
    return fail(405, 'GET, POST, or PUT');
  }

  // Built-in /cos/* object store endpoint for live snapshot migration (PUT, GET/HEAD with 206 Range + ETag).
  if (path === '/cos' || path.startsWith('/cos/')) {
    const key = path.slice(5);
    if (!key) {
      if (request.method !== 'GET') return fail(405, 'GET');
      let items = [];
      try {
        items = readdirSync(cosDir).map(name => {
          const full = join(cosDir, name);
          const st = statSync(full);
          return st.isFile() ? {key: name, size: st.size, mtime: st.mtimeMs} : null;
        }).filter(Boolean);
      } catch {}
      response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
      return response.end(JSON.stringify({cosDir, items}));
    }
    const clean = basename(key);
    if (!clean || clean !== key || clean.startsWith('.')) return fail(400, 'invalid cos key');
    const target = join(cosDir, clean);
    if (request.method === 'PUT') {
      const chunks = [];
      request.on('data', c => chunks.push(c));
      request.on('end', () => {
        const buf = Buffer.concat(chunks);
        mkdirSync(cosDir, {recursive: true});
        writeFileSync(target, buf);
        const etag = `"${createHash('sha256').update(buf).digest('hex').slice(0, 32)}"`;
        response.writeHead(200, {...headers, 'Content-Type': 'application/json', 'ETag': etag});
        response.end(JSON.stringify({ok: true, key: clean, size: buf.length, etag, path: target}));
      });
      return;
    }
    if (request.method !== 'GET' && request.method !== 'HEAD') return fail(405, 'GET, HEAD, or PUT');
    let st;
    try {
      st = statSync(target);
    } catch {
      return fail(404, 'not found');
    }
    if (!st.isFile()) return fail(404, 'not found');
    return serveFileWithRange(request, response, headers, target, st, 'application/octet-stream');
  }

  if (request.method !== 'GET' && request.method !== 'HEAD') return fail(405, 'GET or HEAD');
  let file = resolve(join(root, path));
  if (file !== root && !file.startsWith(root + sep)) return fail(403, 'outside the directory');
  let stat;
  try {
    stat = statSync(file);
    if (stat.isDirectory()) stat = statSync(file = join(file, 'index.html'));
  } catch {
    return fail(404, 'not found');
  }
  if (!stat.isFile()) return fail(404, 'not found');
  return serveFileWithRange(request, response, headers, file, stat,
                            types[extname(file)] || 'application/octet-stream');
});

// Minimal RFC 6455 binary WebSocket <-> TCP bridge for Post-copy Live Migration:
//   ws://HOST:PORT/postcopy?target=127.0.0.1:19421
function wsEncodeBinary(payload) {
  const len = payload.length;
  let hdr;
  if (len < 126) {
    hdr = Buffer.from([0x82, len]);
  } else if (len < 65536) {
    hdr = Buffer.alloc(4);
    hdr[0] = 0x82; hdr[1] = 126; hdr.writeUInt16BE(len, 2);
  } else {
    hdr = Buffer.alloc(10);
    hdr[0] = 0x82; hdr[1] = 127; hdr.writeBigUInt64BE(BigInt(len), 2);
  }
  return Buffer.concat([hdr, payload]);
}

server.on('upgrade', (request, socket) => {
  const url = new URL(request.url, 'http://host');
  if (url.pathname !== '/postcopy') return socket.destroy();
  const target = url.searchParams.get('target') || '';
  const m = target.match(/^([^:]+):(\d+)$/);
  const key = request.headers['sec-websocket-key'];
  if (!m || !key) return socket.destroy();
  const accept = createHash('sha1').update(`${key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`).digest('base64');
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Upgrade: websocket\r\n' +
    'Connection: Upgrade\r\n' +
    `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
  );
  const tcp = createConnection({host: m[1], port: Number(m[2])});
  tcp.setNoDelay(true);
  tcp.on('data', (chunk) => {
    if (!socket.destroyed) socket.write(wsEncodeBinary(chunk));
  });
  tcp.on('close', () => socket.end());
  tcp.on('error', () => socket.destroy());

  let wsBuf = Buffer.alloc(0);
  socket.on('data', (chunk) => {
    wsBuf = wsBuf.length ? Buffer.concat([wsBuf, chunk]) : chunk;
    while (wsBuf.length >= 2) {
      const op = wsBuf[0] & 0x0f;
      const masked = (wsBuf[1] & 0x80) !== 0;
      let len = wsBuf[1] & 0x7f;
      let off = 2;
      if (len === 126) {
        if (wsBuf.length < 4) return;
        len = wsBuf.readUInt16BE(2);
        off = 4;
      } else if (len === 127) {
        if (wsBuf.length < 10) return;
        len = Number(wsBuf.readBigUInt64BE(2));
        off = 10;
      }
      const need = off + (masked ? 4 : 0) + len;
      if (wsBuf.length < need) return;
      let payload = wsBuf.subarray(off + (masked ? 4 : 0), need);
      if (masked) {
        const mask = wsBuf.subarray(off, off + 4);
        const unmasked = Buffer.allocUnsafe(len);
        for (let i = 0; i < len; ++i) unmasked[i] = payload[i] ^ mask[i & 3];
        payload = unmasked;
      }
      wsBuf = wsBuf.subarray(need);
      if (op === 8) { tcp.end(); socket.end(); return; }
      if (op === 9) { socket.write(Buffer.from([0x8a, 0])); continue; }
      if ((op === 2 || op === 0) && payload.length) tcp.write(payload);
    }
  });
  socket.on('close', () => tcp.destroy());
  socket.on('error', () => tcp.destroy());
});

server.listen(port, host, () => {
  const {port: bound} = server.address();
  process.stdout.write(`vmia: serving ${root} (cos: ${cosDir}) at http://${host}:${bound}/${isolation ? '' : ' (not cross-origin isolated)'}\n`);
});
