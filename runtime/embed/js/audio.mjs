// The guest's sound on its way out of the module (host/wasm/audio.c): what vmia.wasm's audio_* calls
// become messages to `port`, a MessagePort or anything with its postMessage (`output.audio` of vmia.mjs).
// Whoever plays them is on the other side: the browser page's mixer (embed/web/mixer.mjs), a test.
//
//   {what: 'open', order, stream, at, rate, channels}
//   {what: 'write', order, stream, at, pcm}   pcm: an ArrayBuffer of S16LE samples, interleaved
//   {what: 'drop', order, stream, at}         what is not heard yet is forgotten
//   {what: 'close', order, stream, at}        what was written is still heard
//   {what: 'port', port}                      another worker's messages come from this port too
//
// `at` is when, in milliseconds of Date.now(): the one clock a worker shares with an AudioWorklet.
// `order` counts 0, 1, 2, ... over all of them: the workers of vmia-mt.wasm have a port each, and a
// guest thread moves between them, so the receiver puts the messages in this order.
//
// No imports: mt_worker.mjs and the single-file page (tools/build_html.py) take this file as it is.

export function audioImports(port, bytes) {
  const send = (what, order, stream, more = {}, transfer = []) => {
    if (!port) return -1;
    port.postMessage({what, order: order >>> 0, stream: stream >>> 0, at: Date.now(), ...more}, transfer);
    return 0;
  };
  return {
    audio_open: (order, stream, rate, channels) => send('open', order, stream, {rate, channels}),
    audio_write: (order, stream, at, length) => {
      const pcm = bytes().slice(at >>> 0, (at >>> 0) + (length >>> 0)).buffer;
      return send('write', order, stream, {pcm}, [pcm]);
    },
    audio_drop: (order, stream) => { send('drop', order, stream); },
    audio_close: (order, stream) => { send('close', order, stream); },
  };
}
