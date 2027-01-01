// The modules made ahead of time come through a worker of their own (refactor/39-aot.md, section 10.2).
// The instance's first worker sleeps while it waits for a block of a lazy source, and what it was
// downloading meanwhile is read by nobody. The browser has one connection to the site (HTTP/2), with
// room for so many bytes that were not read: a few modules fill it, and then the block that would wake
// the first worker cannot come either. So what is large is downloaded by a worker that never sleeps.

import {fetchAgain} from './js/ranges.mjs';

// What holds a module, compiled: a Blob or a Response as it streams, whose bytes then never come into
// JavaScript, to wait there for the collector as long as the shell runs; where the browser cannot, or a
// server calls it something else than WebAssembly, and for bytes, from the bytes.
export async function compileFrom(source) {
  if (source instanceof Blob) source = new Response(source, {headers: {'content-type': 'application/wasm'}});
  if (!(source instanceof Response)) return WebAssembly.compile(source);
  if (WebAssembly.compileStreaming && /^application\/wasm$/i.test(source.headers.get('content-type') ?? ''))
    return WebAssembly.compileStreaming(source);
  return WebAssembly.compile(await source.arrayBuffer());
}

// The bytes at `url`, whose digest is `integrity`. A browser that checks it says the same of bytes that are
// wrong and of a line that was cut off. Here the second is asked for again and the first is not; in a page
// that is not secure, which cannot make a digest itself, neither is.
export async function fetchBytes(url, integrity, waiting) {
  const {subtle} = crypto;
  const bytes = async response => new Uint8Array(await response.arrayBuffer());
  if (!subtle) {
    const response = await fetch(url, {integrity});
    if (!response.ok) throw new Error(`${url}: ${response.status}`);
    return bytes(response);
  }
  return fetchAgain(url, {cache: 'no-cache'}, async response => {
    const got = await bytes(response);
    const digest = new Uint8Array(await subtle.digest('SHA-256', got));
    if (`sha256-${btoa(String.fromCharCode(...digest))}` !== integrity) throw new Error(`${url}: not the bytes that were asked for`);
    return got;
  }, {waiting});
}

// The module at `url`, compiled; the browser checks its digest against `integrity`. The browser's cache is
// what keeps it for the next visit, with the machine code made of it, and only of an answer compiled as it
// comes: that is how it is asked for first.
export async function fetchModule(url, integrity) {
  try {
    const response = await fetch(url, {integrity});
    if (response.ok) return await compileFrom(response);
  } catch (error) {
    if (error instanceof WebAssembly.CompileError) throw error;
  }
  return compileFrom(await fetchBytes(url, integrity));
}

export class Downloads {
  #worker = null;
  #waiting = new Map(); // a request's number -> its promise's {resolve, reject}
  #count = 0;

  // Where no worker can be made, this one downloads for itself.
  static async start() {
    const downloads = new Downloads();
    let worker;
    try {
      worker = new Worker(new URL('./downloads_worker.mjs', import.meta.url), {type: 'module'});
    } catch {
      return downloads;
    }
    // It must run by the time this worker sleeps, whose event loop starts it.
    const ready = await new Promise(resolve => {
      worker.onmessage = ({data}) => resolve(data === 'ready');
      worker.onerror = event => { event.preventDefault?.(); resolve(false); };
    });
    if (!ready) {
      worker.terminate();
      return downloads;
    }
    worker.onmessage = ({data: {id, error, module}}) => {
      const {resolve, reject} = downloads.#waiting.get(id);
      downloads.#waiting.delete(id);
      if (error === undefined) resolve(module);
      else reject(new Error(error));
    };
    downloads.#worker = worker;
    return downloads;
  }

  // fetchModule, there.
  module(url, integrity) {
    if (!this.#worker) return fetchModule(url, integrity);
    const id = ++this.#count;
    this.#worker.postMessage({id, url: String(url), integrity});
    return new Promise((resolve, reject) => this.#waiting.set(id, {resolve, reject}));
  }
}
