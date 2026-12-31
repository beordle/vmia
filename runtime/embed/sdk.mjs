// Public entry for @vmia/runtime and the static browser demo.
import {Vmia} from './js/vmia.mjs';
export {Vmia, AotTier2Scheduler} from './js/vmia.mjs';
export {fetchRange} from './js/ranges.mjs';
export {WispNetwork} from './wisp/client.mjs';
export {connectPostCopyWs, connectPostCopyTcp, servePostCopyTcp} from './js/postcopy.mjs';
export {connectPostCopyWebRTC, servePostCopyWebRTC} from './js/webrtc_postcopy.mjs';

export async function compileRuntime({threads = false} = {}) {
  const url = threads ? new URL('./vmia-mt.wasm', import.meta.url) : new URL('./vmia.wasm', import.meta.url);
  if (url.protocol === 'file:' && globalThis.process?.versions?.node) {
    const {readFile} = await import('node:fs/promises');
    return WebAssembly.compile(await readFile(url));
  }
  const response = await fetch(url);
  if (!response.ok) throw new Error(`${url}: ${response.status} ${response.statusText}`);
  if (WebAssembly.compileStreaming && response.headers.get('content-type')?.startsWith('application/wasm'))
    return WebAssembly.compileStreaming(response);
  return WebAssembly.compile(await response.arrayBuffer());
}

export async function createRuntime({threads = false, ...output} = {}) {
  return Vmia.load(await compileRuntime({threads}), output);
}
