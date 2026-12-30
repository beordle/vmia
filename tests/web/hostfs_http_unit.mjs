// runtime/embed/js/hostfs_http.mjs against a server of its own in this process: what a guest's file
// calls send and get, and that a thread keeps neither a request nor its bytes once a call is done.
import assert from 'node:assert/strict';
import {httpHostfsConfig, httpHostfsImports} from '../../runtime/embed/js/hostfs_http.mjs';

assert.equal(httpHostfsConfig({baseUrl: '/fs'}), null, 'no way to ask a server');

const files = new Map(), answers = [], bodies = [];
let requests = 0;
globalThis.XMLHttpRequest = class {
  constructor() { ++requests; }
  open(method, url) {
    this.url = new URL(url, 'http://host');
    this.status = 0;
  }
  send(body) {
    assert.equal(this.url.searchParams.get('token'), 'secret');
    const operation = this.url.pathname.replace('/fs/', ''), query = Object.fromEntries(this.url.searchParams);
    const file = files.get(query.path);
    this.status = 200;
    if (operation === 'pwrite') {
      const at = Number(query.offset), whole = new Uint8Array(Math.max(file?.length ?? 0, at + body.length));
      if (file) whole.set(file);
      whole.set(body, at);
      files.set(query.path, whole);
      bodies.push(body.buffer);
    } else if (!file) {
      this.status = 404;
    } else if (operation === 'pread') {
      assert.equal(this.responseType, 'arraybuffer');
      const at = Number(query.offset);
      this.response = file.slice(at, at + Number(query.length)).buffer;
      answers.push(this.response);
    } else {
      assert.equal(this.responseType, '', 'an answer that is text, after one that was bytes');
      assert.equal(operation, 'fstat');
      this.responseText = JSON.stringify({size: file.length, mode: 0o644});
    }
  }
};

assert.equal(httpHostfsConfig(null), null);
assert.equal(httpHostfsConfig({fstat() {}}), null, 'an embedder without a server');
const memory = new WebAssembly.Memory({initial: 2, maximum: 2, shared: true});
const calls = httpHostfsImports(httpHostfsConfig({baseUrl: '/fs/', token: 'secret'}), () => memory);
const bytes = new Uint8Array(memory.buffer), path = new TextEncoder().encode('/workspace/a');
bytes.set(path);
for (let i = 0; i < 65536; ++i) bytes[1024 + i] = i * 7;
for (let part = 0; part < 4; ++part)
  assert.equal(calls.hostfs_pwrite(0, path.length, BigInt(part * 65536), 1024, 65536), 65536);
assert.equal(calls.hostfs_stat(0, path.length, 512, 520, 528), 0);
assert.equal(new DataView(memory.buffer).getBigUint64(512, true), 262144n);
const wanted = bytes.slice(1024 + 100, 1024 + 65536);
bytes.fill(0, 1024);
assert.equal(calls.hostfs_pread(0, path.length, 196708n, 1024, 100000), 65436, 'fewer at the end of the file');
assert.deepEqual(bytes.slice(1024, 1024 + 65436), wanted);
assert.equal(calls.hostfs_stat(0, path.length, 512, 520, 528), 0);
assert.equal(calls.hostfs_pread(0, path.length - 1, 0n, 1024, 10), -1, 'a file that is not there');

assert.equal(requests, 1);
if (ArrayBuffer.prototype.transfer)
  assert.ok([...answers, ...bodies].every(buffer => buffer.byteLength === 0), 'what a request moved is let go of');
console.log('hostfs_http: ok');
