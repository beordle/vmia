#!/usr/bin/env node
// A development server for the page (refactor/39-terminals.md, section 6), with nothing but Node:
// serves the directory runtime/tools/build_web.sh wrote, with the types a browser insists on
// (application/wasm for WebAssembly.compileStreaming, text/javascript for modules) and the headers
// that make the page cross-origin isolated (COOP and COEP), which SharedArrayBuffer needs; the page
// works without them too (--no-isolation shows it).
//
//   node runtime/embed/web/serve.mjs DIR [--port PORT] [--host HOST] [--no-isolation] [--shared DIR]
//       [--ticket-secret-file FILE] [--site-json FILE]
//
// Listens on 127.0.0.1:8080 by default. Only for development: it serves every file below DIR.
// /s is the shared sessions of the page's Share link (cloudflare/snapshots.mjs, the Worker's own
// code), kept in --shared DIR (default: a new directory under the system's temporary one).
// Every response has the site's security headers (cloudflare/headers.mjs: the content security
// policy as the Worker sends it, with http: and ws: connections besides, to this machine's relay).
// /ticket mints the Wisp relay's tickets as the Worker does (cloudflare/site.mjs handleTicket) with
// the secret in --ticket-secret-file FILE, for a Node relay given the same file
// (refactor/40-wisp.md, section 7.2); without it /ticket is 503. --site-json FILE is served as
// /site.json in place of DIR's (check H: one directory, pages with and without the site's relay).
import {createServer} from 'node:http';
import {createConnection} from 'node:net';
import {createHash} from 'node:crypto';
import {createReadStream, createWriteStream, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync,
        writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {basename, extname, join, resolve, sep} from 'node:path';
import {Readable} from 'node:stream';
import {pipeline} from 'node:stream/promises';
import {handleSnapshots} from './cloudflare/snapshots.mjs';
import {handleTicket, IMMUTABLE} from './cloudflare/site.mjs';
import {securityHeaders} from './cloudflare/headers.mjs';

const types = {
  '.html': 'text/html; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.wasm': 'application/wasm',
  '.json': 'application/json',
  '.txt': 'text/plain; charset=utf-8',
  '.sh': 'text/plain; charset=utf-8',
  '.ps1': 'text/plain; charset=utf-8',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.gif': 'image/gif',
  '.webp': 'image/webp',
  '.svg': 'image/svg+xml',
  '.ico': 'image/x-icon',
  '.woff': 'font/woff',
  '.woff2': 'font/woff2',
  '.ttf': 'font/ttf',
  '.otf': 'font/otf',
};

const usage = 'usage: node serve.mjs DIR [--port PORT] [--host HOST] [--cos DIR] [--guest-fs DIR] [--shared DIR] [--no-isolation] ' +
  '[--ticket-secret-file FILE] [--site-json FILE]';
const args = process.argv.slice(2);
let root = null, cosDir = null, guestFsDir = null, sharedDir = null, port = 8080, host = '127.0.0.1', isolation = true;
let ticketSecret = null, siteJson = null;
while (args.length) {
  const word = args.shift();
  if (word === '--port') port = Number(args.shift());
  else if (word === '--shared') sharedDir = resolve(args.shift());
  else if (word === '--host') host = args.shift();
  else if (word === '--cos') cosDir = resolve(args.shift());
  else if (word === '--guest-fs') guestFsDir = resolve(args.shift());
  else if (word === '--no-isolation') isolation = false;
  else if (word === '--ticket-secret-file') ticketSecret = readFileSync(args.shift(), 'utf8').trim();
  else if (word === '--site-json') siteJson = resolve(args.shift());
  else if (!word.startsWith('-') && root === null) root = resolve(word);
  else root = undefined;
}
if (!root || !Number.isInteger(port) || !host) {
  process.stderr.write(`${usage}\n`);
  process.exit(2);
}
if (!cosDir) cosDir = join(root, 'cos');
if (!sharedDir) {
  // A directory of its own, gone when the server stops.
  sharedDir = mkdtempSync(join(tmpdir(), 'vmia-shared-'));
  const made = sharedDir;
  process.on('exit', () => rmSync(made, {recursive: true, force: true}));
  for (const signal of ['SIGINT', 'SIGTERM']) process.on(signal, () => process.exit(0));
}
mkdirSync(sharedDir, {recursive: true});

// The shared sessions' store: R2's methods (put, head, get with a range, delete) over a directory,
// one file and its metadata (NAME.json) a key.
class DirectoryStore {
  constructor(dir) { this.dir = dir; }
  #file(key) { return join(this.dir, key.replace(/\//g, '_')); }
  async put(key, body, {customMetadata = {}} = {}) {
    const file = this.#file(key);
    const hash = createHash('sha256');
    let size = 0;
    const counted = Readable.fromWeb(body).on('data', chunk => { hash.update(chunk); size += chunk.length; });
    await pipeline(counted, createWriteStream(file));
    writeFileSync(`${file}.json`, JSON.stringify({customMetadata, size, httpEtag: `"${hash.digest('hex').slice(0, 32)}"`}));
  }
  async head(key) {
    try { return JSON.parse(readFileSync(`${this.#file(key)}.json`, 'utf8')); } catch { return null; }
  }
  async get(key, {range} = {}) {
    const object = await this.head(key);
    if (!object) return null;
    const options = range ? {start: range.offset, end: range.offset + range.length - 1} : {};
    return {...object, body: object.size ? Readable.toWeb(createReadStream(this.#file(key), options)) : null};
  }
  async delete(key) {
    rmSync(this.#file(key), {force: true});
    rmSync(`${this.#file(key)}.json`, {force: true});
  }
}
const sharedStore = new DirectoryStore(sharedDir);

// A Node request as a fetch Request to handleSnapshots, its Response written back.
const serveShared = async (request, response, headers) => {
  const init = {method: request.method, headers: request.headers};
  if (request.method !== 'GET' && request.method !== 'HEAD') {
    init.body = Readable.toWeb(request);
    init.duplex = 'half';
  }
  const origin = `http://${request.headers.host}`;
  const answer = await handleSnapshots(new Request(new URL(request.url, origin), init), sharedStore,
                                       {ip: request.socket.remoteAddress});
  const merged = Object.fromEntries(Object.entries(headers).map(([name, value]) => [name.toLowerCase(), value]));
  response.writeHead(answer.status, {...merged, ...Object.fromEntries(answer.headers)});
  if (!answer.body || request.method === 'HEAD') return response.end();
  await pipeline(Readable.fromWeb(answer.body), response);
};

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
  if (request.headers['if-none-match']?.split(',').some(tag => tag.trim() === etag)) {
    response.writeHead(304, baseHeaders);
    return response.end();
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
const casBlobs = new Map();    // key -> Buffer (immutable CAS blobs simulating R2)
const workspaces = new Map();  // id -> { id, head_rev, head_manifest, memory_blob, lease_token, revs: [] }

function getOrCreateWs(id) {
  let ws = workspaces.get(id);
  if (!ws) {
    ws = {
      id,
      head_rev: 0,
      head_manifest: '',
      memory_blob: '',
      lease_token: `lease-${Math.random().toString(36).slice(2, 10)}`,
      revs: [],
    };
    workspaces.set(id, ws);
  }
  return ws;
}

const server = createServer((request, response) => {
  const headers = {'Cache-Control': 'no-cache'};
  // Said either way: a 304 leaves what it does not name as the browser kept it, from a server that ran
  // the other way on this port.
  headers['Cross-Origin-Opener-Policy'] = isolation ? 'same-origin' : 'unsafe-none';
  headers['Cross-Origin-Embedder-Policy'] = isolation ? 'require-corp' : 'unsafe-none';
  if (isolation) headers['Cross-Origin-Resource-Policy'] = 'same-origin';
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
  Object.assign(headers, securityHeaders(path.replace(/^\/+/, '').replace(/(^|\/)$/, '$1index.html'), {local: true}));

  if (path === '/ticket') {
    const ip = request.socket.remoteAddress?.replace(/^::ffff:/, '');
    handleTicket(new Request(new URL(request.url, 'http://host'), {method: request.method}), {secret: ticketSecret, ip})
      .then(async answer => {
        response.writeHead(answer.status, {...headers, ...Object.fromEntries(answer.headers)});
        response.end(Buffer.from(await answer.arrayBuffer()));
      }, error => fail(500, error.message));
    return;
  }
  if (path === '/site.json' && siteJson) {
    const stat = statSync(siteJson);
    return serveFileWithRange(request, response, headers, siteJson, stat, types['.json']);
  }

  // Host-offloaded WebView same-origin static files: /guest-fs/<abs-guest-path>
  if (path.startsWith('/guest-fs/') && guestFsDir) {
    const rel = path.slice('/guest-fs/'.length);
    const full = resolve(guestFsDir, rel);
    if (full !== guestFsDir && !full.startsWith(guestFsDir + sep)) return fail(403, 'forbidden');
    let stat;
    try { stat = statSync(full); } catch { return fail(404, 'not found'); }
    if (!stat.isFile()) return fail(404, 'not found');
    const ext = extname(full).toLowerCase();
    const mime = types[ext] ?? 'application/octet-stream';
    const wvHeaders = {
      'Cache-Control': 'no-cache',
      'Content-Type': mime,
      'Cross-Origin-Resource-Policy': 'same-origin',
      'Content-Security-Policy': "default-src * 'unsafe-inline' 'unsafe-eval' data: blob:; frame-ancestors 'self'",
    };
    if (isolation) {
      wvHeaders['Cross-Origin-Opener-Policy'] = 'same-origin';
      wvHeaders['Cross-Origin-Embedder-Policy'] = 'require-corp';
    }
    if (ext === '.html' || ext === '.htm') {
      const shim = `<script>(function(){var cfg={};try{cfg=JSON.parse(window.name||'{}');}catch{}` +
        `var vid=cfg.vmiaWv|0;if(!vid){var m=/^vmia-wv-(\\d+)$/.exec(window.name||'');vid=m?+m[1]:0;}` +
        `var parentPost=window.parent.postMessage.bind(window.parent);` +
        `function setUa(u){if(!u)return;try{Object.defineProperty(navigator,'userAgent',{get:function(){return u;},configurable:true});}catch{}}` +
        `if(cfg.ua)setUa(cfg.ua);` +
        `Object.defineProperty(window,'__vmiaSetUa',{value:setUa,configurable:true});` +
        `function mk(h){return{postMessage:function(v){var isObj=v!==null&&typeof v==='object';` +
        `var s=isObj?JSON.stringify(v):String(v==null?'':v);` +
        `parentPost({type:'vmia-wv-msg',id:vid,handler:h,isObj:isObj?1:0,val:s},'*');}};}` +
        `var handlers=new Proxy({},{get:function(t,k){if(typeof k==='string'&&!(k in t))t[k]=mk(k);return t[k];}});` +
        `window.webkit={messageHandlers:handlers};` +
        `function runEval(req,code){var res,isObj=0;try{res=(0,eval)(code);}catch(err){res='';}` +
        `if(res!==null&&typeof res==='object'){isObj=1;try{res=JSON.stringify(res);}catch{res='';}}else{res=res==null?'':String(res);}` +
        `if(req)parentPost({type:'vmia-wv-res',req:req,isObj:isObj,val:res},'*');}` +
        `Object.defineProperty(window,'__vmiaEval',{value:runEval,configurable:true});` +
        `if(Array.isArray(cfg.scripts)){for(var i=0;i<cfg.scripts.length;++i){try{(0,eval)(cfg.scripts[i]);}catch{}}}` +
        `window.addEventListener('message',function(e){var d=e.data;if(!d||d.type!=='vmia-wv-eval')return;runEval(d.req,d.code);});})();</script>`;
      let html = readFileSync(full, 'utf8');
      if (/<head[^>]*>/i.test(html)) html = html.replace(/<head[^>]*>/i, m => m + shim);
      else html = shim + html;
      const body = Buffer.from(html, 'utf8');
      wvHeaders['Content-Length'] = body.length;
      response.writeHead(200, wvHeaders);
      return response.end(body);
    }
    return serveFileWithRange(request, response, wvHeaders, full, stat, mime);
  }

  if (path === '/s' || path.startsWith('/s/')) {
    serveShared(request, response, headers).catch(error => {
      if (!response.headersSent) fail(500, error.message);
      else response.destroy();
    });
    return;
  }

  // Batch dedup probe: POST /api/blobs/have { keys: [...] } -> { have: [true, false, ...] }.
  if (path === '/api/blobs/have') {
    if (request.method !== 'POST') return fail(405, 'POST');
    const chunks = [];
    request.on('data', c => chunks.push(c));
    request.on('end', () => {
      let body = {};
      try { body = JSON.parse(Buffer.concat(chunks).toString('utf8') || '{}'); } catch {}
      const keys = Array.isArray(body.keys) ? body.keys : [];
      const have = keys.map(k => typeof k === 'string' && casBlobs.has(k));
      response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
      response.end(JSON.stringify({have}));
    });
    return;
  }

  // Local R2 CAS blob store simulator: PUT/GET /api/blobs/:key (immutable content-addressed).
  const blobMatch = /^\/api\/blobs\/([0-9a-f]{64})$/.exec(path);
  if (blobMatch) {
    const key = blobMatch[1];
    if (request.method === 'PUT') {
      const chunks = [];
      request.on('data', c => chunks.push(c));
      request.on('end', () => {
        if (!casBlobs.has(key)) casBlobs.set(key, Buffer.concat(chunks));
        response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
        response.end(JSON.stringify({ok: true, key, size: casBlobs.get(key).length}));
      });
      return;
    }
    if (request.method === 'GET') {
      const buf = casBlobs.get(key);
      if (!buf) return fail(404, 'blob not found');
      response.writeHead(200, {
        ...headers,
        'Content-Type': 'application/octet-stream',
        'Cache-Control': 'public, max-age=31536000, immutable',
        'Content-Length': buf.length,
      });
      return response.end(buf);
    }
    return fail(405, 'GET or PUT');
  }

  // Local D1 transactional workspace metadata simulator: /api/ws/:id/(manifest|fork|rollback).
  const wsMatch = /^\/api\/ws\/([A-Za-z0-9_-]{1,64})\/(manifest|fork|rollback)$/.exec(path);
  if (wsMatch) {
    const [, wsId, action] = wsMatch;
    if (action === 'manifest' && request.method === 'GET') {
      const ws = getOrCreateWs(wsId);
      response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
      return response.end(JSON.stringify({
        id: ws.id, head_rev: ws.head_rev, head_manifest: ws.head_manifest,
        memory_blob: ws.memory_blob, lease_token: ws.lease_token,
      }));
    }
    if (request.method === 'POST') {
      const chunks = [];
      request.on('data', c => chunks.push(c));
      request.on('end', () => {
        let body = {};
        try { body = JSON.parse(Buffer.concat(chunks).toString('utf8') || '{}'); } catch {}
        const ws = getOrCreateWs(wsId);
        if (action === 'manifest') {
          if (body.base_rev !== ws.head_rev || (ws.lease_token && body.lease_token !== ws.lease_token)) {
            response.writeHead(409, {...headers, 'Content-Type': 'application/json'});
            return response.end(JSON.stringify({error: 'conflict', head_rev: ws.head_rev}));
          }
          ws.head_rev += 1;
          ws.head_manifest = String(body.manifest_key || '');
          if (body.memory_blob !== undefined) ws.memory_blob = String(body.memory_blob || '');
          ws.revs.push({rev: ws.head_rev, manifest_key: ws.head_manifest, memory_blob: ws.memory_blob, ts: Date.now()});
          response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
          return response.end(JSON.stringify({ok: true, head_rev: ws.head_rev}));
        }
        if (action === 'fork') {
          const newId = body.new_id || `${wsId}-fork-${Math.random().toString(36).slice(2, 7)}`;
          const base = Number.isInteger(body.rev) ? ws.revs.find(r => r.rev === body.rev) : null;
          const forked = {
            id: newId,
            head_rev: base ? base.rev : ws.head_rev,
            head_manifest: base ? base.manifest_key : ws.head_manifest,
            memory_blob: body.include_memory ? (base ? base.memory_blob : ws.memory_blob) : '',
            lease_token: `lease-${Math.random().toString(36).slice(2, 10)}`,
            revs: [{rev: base ? base.rev : ws.head_rev, manifest_key: base ? base.manifest_key : ws.head_manifest, memory_blob: '', ts: Date.now()}],
          };
          workspaces.set(newId, forked);
          response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
          return response.end(JSON.stringify({
            ok: true, id: forked.id, head_rev: forked.head_rev,
            head_manifest: forked.head_manifest, lease_token: forked.lease_token,
          }));
        }
        if (action === 'rollback') {
          const target = ws.revs.find(r => r.rev === Number(body.rev));
          if (!target) return fail(404, 'rev not found');
          ws.head_rev += 1;
          ws.head_manifest = target.manifest_key;
          ws.memory_blob = target.memory_blob;
          ws.revs.push({rev: ws.head_rev, manifest_key: ws.head_manifest, memory_blob: ws.memory_blob, ts: Date.now()});
          response.writeHead(200, {...headers, 'Content-Type': 'application/json'});
          return response.end(JSON.stringify({ok: true, head_rev: ws.head_rev, head_manifest: ws.head_manifest}));
        }
      });
      return;
    }
    return fail(405, 'GET or POST');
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
        if (!entry) entry = {offer: null, answer: null, 'ice-src': [], 'ice-dst': [], ts: Date.now()};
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
  if (IMMUTABLE.test(path.slice(1))) headers['Cache-Control'] = 'public, max-age=31536000, immutable'; // named by its content, as on the site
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
  process.stdout.write(`vmia: serving ${root} (cos: ${cosDir}, shared: ${sharedDir}) at http://${host}:${bound}/${isolation ? '' : ' (not cross-origin isolated)'}\n`);
});
