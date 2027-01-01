// The ranges of a file on an HTTP server that an instance runs from (the root file system's pack, a
// snapshot read lazily; refactor/43-lazy-snapshot-cos.md, section 4.3). What one of them would bring
// is a page of the guest's memory or of its files, which nothing else has: a request that a bad line,
// a server too busy or a laptop asleep has cut off is made again, for PATIENCE_MS from the first that
// failed, as a network file system does. What the server says of the file itself (it is gone, it is
// another version, it has no ranges) is so the next time too, and fails at once.

const PATIENCE_MS = 300000;
const PAUSE_MS = 250, LONGEST_PAUSE_MS = 10000; // twice as long each time

// Whether a status says something of the moment; 0 is a request with no answer.
const passing = status => status === 0 || status === 408 || status === 425 || status === 429 ||
  (status >= 500 && status !== 501 && status !== 505); // these two: it does not know how, and will not

// How long to wait before each new try, until patience ends.
function* pauses(now, patience = PATIENCE_MS) {
  const until = now() + patience;
  for (let pause = PAUSE_MS; now() < until; pause = Math.min(LONGEST_PAUSE_MS, pause * 2)) yield pause;
}

const header = (start, end) => `bytes=${start}-${end - 1}`;

const clock = () => performance.now();

// The bytes [start, end) of `url`, a promise: `options` are fetch's (cache, headers). `sleep` and `now`
// are a test's own time, here and below.
export async function fetchRange(url, start, end, options = {}, {sleep = later, now = clock} = {}) {
  const tries = pauses(now);
  for (;;) {
    const answer = await attempt(url, start, end, options);
    if (answer.bytes?.length === end - start) return answer.bytes;
    const pause = passing(answer.status) ? tries.next() : {done: true};
    if (pause.done) throw new Error(`${url}: ${answer.why ?? `${answer.bytes.length} bytes for a range of ${end - start}`}`);
    await sleep(pause.value);
  }
}

// What `read` makes of the answer to a request for `url`, a promise: for a whole file that a start needs,
// with the same patience, or `patience` ms. Also when the answer is cut off while `read` has it, which
// browsers say with a TypeError or a DOMException; anything else it throws (what came is no WebAssembly,
// there is no memory for it) is so the next time too. `waiting` is called with the error when a request is
// to be made again, and with null once one of those is answered.
export async function fetchAgain(url, options = {}, read = response => response,
                                 {sleep = later, now = clock, waiting, patience} = {}) {
  const tries = pauses(now, patience);
  for (let again = false;; again = true) {
    let status = 0, error;
    try {
      const response = await fetch(url, options);
      if (response.ok) {
        if (again) waiting?.(null);
        return await read(response);
      }
      ({status} = response);
      response.body?.cancel().catch(() => {});
      error = new Error(`${url}: ${status} ${response.statusText}`);
    } catch (cause) {
      if (!(cause instanceof TypeError || cause instanceof DOMException)) throw cause;
      error = new Error(`${url}: ${cause.message}`, {cause});
    }
    const pause = passing(status) ? tries.next() : {done: true};
    if (pause.done) throw error;
    waiting?.(error);
    await sleep(pause.value);
  }
}

const later = ms => new Promise(resolve => setTimeout(resolve, ms));

// One request: {status, bytes}, or {status, why}.
async function attempt(url, start, end, options) {
  try {
    const response = await fetch(url, {...options, headers: {...options.headers, Range: header(start, end)}});
    const {status} = response;
    if (status === 206) return {status, bytes: new Uint8Array(await response.arrayBuffer())};
    response.body?.cancel().catch(() => {}); // 200 is the whole file
    return {status, why: `HTTP ${status} for a range`};
  } catch (error) { // before the answer, or in the middle of it
    return {status: 0, why: error.message};
  }
}

// The same for a worker that may block: the finished XMLHttpRequest, whatever the server said, or null
// when it did not say anything for as long as patience lasts.
export function requestRange(url, start, end, headers = {}, {sleep = block, now = clock} = {}) {
  const tries = pauses(now);
  for (;;) {
    let xhr = new XMLHttpRequest();
    try {
      xhr.open('GET', url, false);
      xhr.responseType = 'arraybuffer';
      xhr.setRequestHeader('Range', header(start, end));
      for (const [name, value] of Object.entries(headers)) xhr.setRequestHeader(name, value);
      xhr.send(null);
    } catch {
      xhr = null;
    }
    if (xhr && !passing(xhr.status)) return xhr;
    const pause = tries.next();
    if (pause.done || !sleep(pause.value)) return xhr;
  }
}

// False where a worker cannot sleep (no shared memory): then there is no trying again either.
function block(ms) {
  if (typeof SharedArrayBuffer === 'undefined') return false;
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
  return true;
}
