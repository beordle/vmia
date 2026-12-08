// The page (refactor/39-terminals.md, section 6): a terminal (xterm.js, runtime/third_party/xterm)
// on the main thread, vmia in a dedicated Web Worker (worker.mjs). The worker runs a login shell on
// the guest's console; what the guest writes comes here as bytes, and what is typed, pasted or
// resized goes there. Nothing of vmia runs on this thread, so a busy guest never stalls the page.
import {Terminal} from './vendor/xterm/xterm.mjs';
import {FitAddon} from './vendor/xterm/addon-fit.mjs';

const status = document.getElementById('status');
const say = (text, failed = false) => {
  status.textContent = text;
  status.classList.toggle('failed', failed);
};

const terminal = new Terminal({
  cursorBlink: true,
  fontFamily: 'ui-monospace, Menlo, Consolas, "DejaVu Sans Mono", monospace',
  fontSize: 14,
  scrollback: 5000,
  theme: {background: '#101010'},
});
const fit = new FitAddon();
terminal.loadAddon(fit);
terminal.open(document.getElementById('terminal'));
fit.fit();

const worker = new Worker(new URL('worker.mjs', import.meta.url), {type: 'module'});
const encoder = new TextEncoder();

// Keys and pastes (xterm.js gives both as onData, a paste bracketed when the guest asked for it).
terminal.onData(text => worker.postMessage({type: 'input', bytes: encoder.encode(text)}));
// What xterm.js reports as binary (some mouse modes) is bytes of 0-255.
terminal.onBinary(text => worker.postMessage({type: 'input', bytes: Uint8Array.from(text, c => c.charCodeAt(0))}));
terminal.onResize(({cols, rows}) => worker.postMessage({type: 'resize', cols, rows}));
new ResizeObserver(() => fit.fit()).observe(document.getElementById('terminal'));

// Where the visit got to (the worker's `trail` messages), kept in localStorage as it goes: a page
// whose process the browser ends (iOS does it to a page it finds too big, or whose engine crashed)
// and loads again finds the last visit's steps unfinished, and says where it stopped. A visit that
// ends the usual way (pagehide) is not reported.
const TRAIL = 'vmia.trail';
const began = performance.now();
const visit = {steps: [], ended: false};
let lastVisit = null;
try {
  lastVisit = JSON.parse(localStorage.getItem(TRAIL) ?? 'null');
} catch {}
const keep = () => {
  try {
    localStorage.setItem(TRAIL, JSON.stringify(visit));
  } catch {}
};
const step = (text, replace = false) => {
  const entry = `${((performance.now() - began) / 1000).toFixed(1)} s ${text}`;
  if (replace && visit.steps.length && visit.steps[visit.steps.length - 1].includes(' running:')) visit.steps.pop();
  visit.steps.push(entry);
  if (visit.steps.length > 40) visit.steps.splice(1, visit.steps.length - 40);
  keep();
};
addEventListener('pagehide', () => {
  visit.ended = true;
  keep();
});
step(`page loaded (${navigator.userAgent})`);

worker.onmessage = ({data}) => {
  switch (data.type) {
  case 'trail': step(data.text, data.replace); break;
  case 'output': terminal.write(data.bytes); break;
  case 'status': say(data.text); break;
  case 'ready':
    say(data.text);
    terminal.focus();
    break;
  case 'exit':
    say(`The shell ended with status ${data.status}. Reload the page for a new one.`);
    break;
  case 'error': say(data.text, true); break;
  case 'aot': globalThis.vmiaAot = data.aot; break;
  }
};
worker.onerror = event => say(`vmia: ${event.message || 'the worker failed to start'}`, true);

// The guest's network (refactor/40-wisp.md) goes through a Wisp relay: the site's default, which
// site.json names when the page was built with one (tools/build_web.sh --wisp), or ?wisp=wss://RELAY/
// in its place; ?wisp=off: none. Without either the guest has no network. Only ws: and wss: URLs
// are taken. ?dns=RULES is the shell's --dns (core/net/dns.h), in place of the relay's default.
const query = new URLSearchParams(location.search);
const site = await fetch('site.json', {cache: 'no-cache'}).then(r => (r.ok ? r.json() : {})).catch(() => ({}));
const wisp = query.has('wisp') ? query.get('wisp') : site.wisp;
const relay = typeof wisp === 'string' && /^wss?:\/\/[^\s]+$/i.test(wisp) ? wisp : undefined;
const dns = query.get('dns') || undefined;
say('Loading vmia.wasm and the root file system…');
if (lastVisit && !lastVisit.ended && lastVisit.steps?.length > 1) {
  const last = lastVisit.steps[lastVisit.steps.length - 1];
  // The first step (the browser) and the last ten.
  const steps = lastVisit.steps, shown = steps.length > 11 ? [steps[0], '…', ...steps.slice(-10)] : steps;
  console.warn('vmia: the last visit stopped unfinished:\n' + lastVisit.steps.join('\n'));
  terminal.write(`\x1b[33mThe last visit stopped unfinished after: ${last}\x1b[0m\r\n` +
    `\x1b[2m${shown.join('\r\n')}\x1b[0m\r\n`);
}
globalThis.vmiaLastVisit = lastVisit;
// ?aot=off: every block in the interpreter (worker.mjs), to compare; ?preload=off, ?translate=off: the
// code made ahead of time compiled only as it is needed, no translator (worker.mjs).
worker.postMessage({type: 'start', cols: terminal.cols, rows: terminal.rows, isolated: self.crossOriginIsolated,
  wisp: relay, dns, aot: query.get('aot'), preload: query.get('preload'), translate: query.get('translate')});
// For the test (tests/web): the terminal's text, as a person reads it; and vmiaAot, what became of
// the code made ahead of time (worker.mjs).
globalThis.vmiaScreen = () => {
  const buffer = terminal.buffer.active, lines = [];
  for (let i = 0; i < buffer.length; ++i) lines.push(buffer.getLine(i).translateToString(true));
  return lines.join('\n').replace(/\n+$/, '');
};
globalThis.vmiaSize = () => ({cols: terminal.cols, rows: terminal.rows});
