// The backend of /dev/vmia-swap (swap.mjs) for a page whose server keeps the areas, in memory or in
// a file of its own: `swap: {module: <this file's URL>, config: {baseUrl, token}}`.
//
// Synchronous requests, because a guest's thread waits for its bytes. Those of an area go in the
// body, whatever they are:
//
//   POST open                            the new area's number
//   POST write?area=A&offset=O           the bytes written
//   GET  read?area=A&offset=O&length=L   the area's bytes, fewer at its end
//   POST discard?area=A&offset=O&length=L, POST close?area=A, POST end
//
// `token`, when there is one, is in the query too. A failure has a status that is not 200 and, in its
// body, the errno.

import {release} from './shared_memory.mjs';

const EIO = 5;
const PIECE = 1 << 20; // A request costs milliseconds however small it is; the server holds each whole.

export function openSwap({baseUrl, token}) {
  // One for all of a thread's requests: each keeps its bytes until it is collected, and the collector does not count them.
  const xhr = new XMLHttpRequest();
  const request = (method, operation, query = {}, body = null) => {
    xhr.open(method, `${baseUrl}/${operation}?${new URLSearchParams(token ? {token, ...query} : query)}`, false);
    xhr.responseType = method === 'GET' ? 'arraybuffer' : '';
    xhr.send(body);
    return xhr;
  };
  const failure = xhr => {
    const text = typeof xhr.response === 'string' ? xhr.response : new TextDecoder().decode(xhr.response ?? new Uint8Array());
    return -(Number.parseInt(text, 10) || EIO);
  };
  const number = xhr => (xhr.status === 200 ? Number(xhr.responseText) : failure(xhr));
  const inPieces = (bytes, offset, move) => {
    let done = 0;
    while (done < bytes.length) {
      const part = bytes.subarray(done, done + PIECE);
      const moved = move(part, offset + done);
      if (moved < 0) return done || moved;
      done += moved;
      if (moved < part.length) break;
    }
    return done;
  };
  return {
    open: () => number(request('POST', 'open')),
    // A request does not take shared memory: this copy is the one that leaves WebAssembly.
    write: (area, bytes, offset) => inPieces(bytes, offset, (part, at) => {
      const copy = part.slice();
      const written = number(request('POST', 'write', {area, offset: at}, copy));
      release(copy.buffer);
      return written;
    }),
    read: (area, bytes, offset) => inPieces(bytes, offset, (part, at) => {
      const xhr = request('GET', 'read', {area, offset: at, length: part.length});
      if (xhr.status !== 200) return failure(xhr);
      const got = new Uint8Array(xhr.response);
      part.set(got);
      const {length} = got;
      release(got.buffer);
      return length;
    }),
    discard(area, offset, size) {
      const xhr = request('POST', 'discard', {area, offset, length: size});
      return xhr.status === 200 ? 0 : failure(xhr);
    },
    close: area => { request('POST', 'close', {area}); },
    end: () => { request('POST', 'end'); },
  };
}
