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
import {createReadStream, statSync} from 'node:fs';
import {extname, join, resolve, sep} from 'node:path';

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

const usage = 'usage: node serve.mjs DIR [--port PORT] [--host HOST] [--no-isolation]';
const args = process.argv.slice(2);
let root = null, port = 8080, host = '127.0.0.1', isolation = true;
while (args.length) {
  const word = args.shift();
  if (word === '--port') port = Number(args.shift());
  else if (word === '--host') host = args.shift();
  else if (word === '--no-isolation') isolation = false;
  else if (!word.startsWith('-') && root === null) root = resolve(word);
  else root = undefined;
}
if (!root || !Number.isInteger(port) || !host) {
  process.stderr.write(`${usage}\n`);
  process.exit(2);
}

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
  if (request.method !== 'GET' && request.method !== 'HEAD') return fail(405, 'GET or HEAD');
  let path;
  try {
    path = decodeURIComponent(new URL(request.url, 'http://host').pathname);
  } catch {
    return fail(400, 'bad path');
  }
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
  response.writeHead(200, {
    ...headers,
    'Content-Type': types[extname(file)] || 'application/octet-stream',
    'Content-Length': stat.size,
  });
  if (request.method === 'HEAD') return response.end();
  createReadStream(file).pipe(response);
});
server.listen(port, host, () => {
  const {port: bound} = server.address();
  process.stdout.write(`vmia: serving ${root} at http://${host}:${bound}/${isolation ? '' : ' (not cross-origin isolated)'}\n`);
});
