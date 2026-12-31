// The worker that reads an instance's lazy HTTP sources ahead (read_ahead.mjs): it has an event loop
// that nothing blocks, which the instance's own workers do not. Vmia.readAhead starts it.
import {RangeBlocks} from './blocks.mjs';
import {readAhead} from './read_ahead.mjs';

// Past the browser's cache, which gives the parts of one URL one after another.
const reader = (url, etag) => async (start, end) => {
  const response = await fetch(url, {headers: {Range: `bytes=${start}-${end - 1}`}, cache: 'no-store'});
  const has = etag ? response.headers.get('etag') : null; // null too where CORS hides it
  if (response.status !== 206 || (has && has !== etag)) {
    response.body?.cancel().catch(() => {});
    throw new Error(`HTTP ${response.status} for a range`);
  }
  return new Uint8Array(await response.arrayBuffer());
};

onmessage = ({data: {url, etag, blocks, whole}}) => void readAhead(new RangeBlocks(blocks), reader(url, etag), {whole});
postMessage('ready');
