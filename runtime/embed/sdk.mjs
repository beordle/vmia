// Public entry for @vmia/runtime and the static browser demo.
import {Vmia} from './js/vmia.mjs';
export {Vmia, AotTier2Scheduler} from './js/vmia.mjs';
import {fetchAgain} from './js/ranges.mjs';
export {fetchAgain, fetchRange} from './js/ranges.mjs';
export {WispNetwork} from './wisp/client.mjs';
export {connectPostCopyWs, connectPostCopyTcp, servePostCopyTcp} from './js/postcopy.mjs';
export {connectPostCopyWebRTC, servePostCopyWebRTC} from './js/webrtc_postcopy.mjs';

// A request that fails for the moment is made again, for five minutes; `waiting` is called with the error
// each time, and with null once the server answers (ranges.mjs, fetchAgain).
export async function compileRuntime({threads = false, waiting} = {}) {
  const url = threads ? new URL('./vmia-mt.wasm', import.meta.url) : new URL('./vmia.wasm', import.meta.url);
  if (url.protocol === 'file:' && globalThis.process?.versions?.node) {
    const {readFile} = await import('node:fs/promises');
    return WebAssembly.compile(await readFile(url));
  }
  return fetchAgain(url, {}, async response =>
    WebAssembly.compileStreaming && response.headers.get('content-type')?.startsWith('application/wasm')
      ? WebAssembly.compileStreaming(response)
      : WebAssembly.compile(await response.arrayBuffer()), {waiting});
}

export async function createRuntime({threads = false, waiting, ...output} = {}) {
  return Vmia.load(await compileRuntime({threads, waiting}), output);
}
