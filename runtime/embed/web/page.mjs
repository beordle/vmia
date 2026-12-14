// The page (refactor/39-terminals.md, section 6): a terminal (xterm.js, runtime/third_party/xterm)
// on the main thread, vmia in a dedicated Web Worker (worker.mjs). The worker runs a login shell on
// the guest's console; what the guest writes comes here as bytes, and what is typed, pasted or
// resized goes there. Nothing of vmia runs on this thread, so a busy guest never stalls the page.
//
// With ?gui (or ?gui=COMMAND, words split at spaces) the page is a desktop instead
// (refactor/40-display.md): the guest runs COMMAND (by default a weston desktop) with a Wayland
// compositor, and its windows are drawn on a canvas that the worker draws on itself. Pointer, wheel
// and keys go to the worker; the terminal shows what the guest writes. ?screen=webgl2 or 2d asks
// for that way of drawing first (else WebGPU, then WebGL2, then a 2D canvas). When the way it draws
// is lost (a WebGPU device, a WebGL2 context), the worker asks for a new canvas (`need-canvas`) and
// draws on it the next way: the input is taken on #screen, the canvas's container, which stays.
//
// With ?gpu the guest has a GPU (vmia run --gpu; refactor/41-gpu.md): /dev/dri/renderD128, its
// rendering on the worker's WebGL2.
import {Terminal} from './vendor/xterm/xterm.mjs';
import {FitAddon} from './vendor/xterm/addon-fit.mjs';
import {WebAudioPlayer} from './audio.mjs';

const status = document.getElementById('status');
const pushBackBtn = document.getElementById('pushBackBtn');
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
const query = new URLSearchParams(location.search);
const gui = query.has('gui')
  ? (query.get('gui') || '/usr/bin/weston --backend=wayland --renderer=pixman --fullscreen').split(' ').filter(Boolean)
  : null;
// Auto-detect GPU by default (WebGPU -> WebGL2 -> none). ?gpu=0 or ?gpu=off disables it;
// ?gpu=webgpu or ?gpu=webgl2 pins the backend.
const gpuParam = query.get('gpu');
const gpu = (gpuParam === '0' || gpuParam === 'off' || gpuParam === 'false') ? null : (gpuParam || 'auto');
const audio = query.has('audio');
const audioPlayer = audio ? new WebAudioPlayer() : null;
globalThis.vmiaAudio = audioPlayer;
const restoreUrl = query.get('restore') || undefined;
const postcopyUrl = query.get('postcopy') || undefined;
const liveMigrated = Boolean(restoreUrl || postcopyUrl);
const fit = new FitAddon();
terminal.loadAddon(fit);
terminal.open(document.getElementById('terminal'));
if (liveMigrated) terminal.options.convertEol = true;
fit.fit();

const worker = new Worker(new URL('worker.mjs', import.meta.url), {type: 'module'});
const encoder = new TextEncoder();

// Keys and pastes (xterm.js gives both as onData, a paste bracketed when the guest asked for it).
// A live-migrated process is taken to use pipe stdin/stdout (a native `vmia run` without -t; a
// snapshot does keep a pseudo-terminal, refactor/11-snapshot.md), so in ?restore= mode translate
// CR to LF and locally echo lines to the terminal.
let pipeLine = '';
terminal.onData(text => {
  if (!liveMigrated) {
    worker.postMessage({type: 'input', bytes: encoder.encode(text)});
    return;
  }
  for (const ch of text) {
    if (ch === '\r' || ch === '\n') {
      terminal.write('\r\n');
      const line = `${pipeLine}\n`;
      pipeLine = '';
      worker.postMessage({type: 'input', bytes: encoder.encode(line)});
    } else if (ch === '\x7f' || ch === '\b') {
      if (pipeLine.length > 0) {
        pipeLine = pipeLine.slice(0, -1);
        terminal.write('\b \b');
      }
    } else if (ch === '\x03') {
      pipeLine = '';
      terminal.write('^C\r\n');
    } else {
      pipeLine += ch;
      terminal.write(ch);
    }
  }
});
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

// Push Back (refactor/11-snapshot.md): a push is out from the click until the worker says how it
// went; then the button is there again, and the keys go back to the terminal.
let pushing = false;
const pushed = () => {
  pushing = false;
  if (pushBackBtn) pushBackBtn.disabled = false;
  if (!gui) terminal.focus();
};

worker.onmessage = ({data}) => {
  switch (data.type) {
  case 'trail': step(data.text, data.replace); break;
  case 'output': terminal.write(data.bytes); break;
  case 'status': say(data.text); break;
  case 'ready':
    say(data.text);
    if (data.screen) globalThis.vmiaDrawnWith = data.screen;
    if (pushBackBtn) pushBackBtn.disabled = false;
    if (!gui) terminal.focus();
    break;
  case 'pushed':
    pushed();
    say(`Pushed snapshot (${(data.size / 1024).toFixed(0)} KiB) -> ${data.url}${data.path ? ` (${data.path})` : ''}`);
    globalThis.vmiaLastPushed = data;
    break;
  case 'exit':
    pushing = false;
    if (pushBackBtn) pushBackBtn.disabled = true;
    say(`The shell ended with status ${data.status}. Reload the page for a new one.`);
    break;
  case 'error':
    // A push that was refused (vmia: no snapshot: core's reason) can be tried again.
    if (pushing) pushed();
    say(data.text, true);
    break;
  case 'need-canvas': newCanvas(); break;
  case 'drawn-with':
    say(data.text);
    globalThis.vmiaDrawnWith = data.kind;
    break;
  case 'aot': globalThis.vmiaAot = data.aot; break;
  case 'audio-open': audioPlayer?.open(data.id, data.rate, data.channels, data.bits); break;
  case 'audio-write': audioPlayer?.write(data.id, data.pcm); break;
  case 'audio-close': audioPlayer?.close(data.id); break;
  }
};
worker.onerror = event => say(`vmia: ${event.message || 'the worker failed to start'}`, true);

// The guest's network (refactor/40-wisp.md) goes through a Wisp relay: the site's default, which
// site.json names when the page was built with one (tools/build_web.sh --wisp), or ?wisp=wss://RELAY/
// in its place; ?wisp=off: none. Without either the guest has no network. Only ws: and wss: URLs
// are taken. ?dns=RULES is the shell's --dns (core/net/dns.h), in place of the relay's default.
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
// code made ahead of time compiled only as it is needed, no translator (worker.mjs). The guest's
// network and the code made ahead of time are the same with a desktop.
if (pushBackBtn) {
  pushBackBtn.addEventListener('click', () => {
    pushBackBtn.disabled = true;
    pushing = true;
    say('Taking live snapshot and uploading to /cos/from-web.snap…');
    worker.postMessage({type: 'push_back', url: query.get('push') || '/cos/from-web.snap'});
  });
}

const settings = {isolated: self.crossOriginIsolated, wisp: relay, dns, aot: query.get('aot'),
                  preload: query.get('preload'), translate: query.get('translate'),
                  restore: restoreUrl, postcopy: postcopyUrl, lazyRoot: query.get('lazy-root')};
if (gui) startDesktop();
else worker.postMessage({type: 'start', gpu, audio, cols: terminal.cols, rows: terminal.rows, ...settings});

// The desktop's canvas, handed to the worker, and the input on it.
function startDesktop() {
  document.body.classList.add('desktop');
  // The terminal shows what the guest writes to a pipe, not to a terminal: no tty turns its
  // line feeds into new lines.
  terminal.options.convertEol = true;
  fit.fit();
  const element = document.getElementById('screen');
  element.tabIndex = 0;
  const {width, height, ratio} = screenSize();
  const canvas = offscreen(element.querySelector('canvas'));
  const prefer = query.get('screen') ? [query.get('screen'), 'webgpu', 'webgl2', '2d'] : undefined;
  worker.postMessage({type: 'start', gui, gpu, audio, canvas, width, height, ratio, prefer, ...settings}, [canvas]);
  new ResizeObserver(() => worker.postMessage({type: 'screen', ...screenSize()})).observe(element);
  const at = event => {
    const rect = element.getBoundingClientRect();
    return {x: event.clientX - rect.left, y: event.clientY - rect.top};
  };
  element.addEventListener('pointermove', event => worker.postMessage({type: 'pointer', ...at(event)}));
  element.addEventListener('pointerleave', () => worker.postMessage({type: 'leave'}));
  element.addEventListener('pointerdown', event => {
    element.focus();
    element.setPointerCapture(event.pointerId);
    worker.postMessage({type: 'pointer', ...at(event)});
    worker.postMessage({type: 'button', button: event.button, pressed: true});
  });
  element.addEventListener('pointerup', event => worker.postMessage({type: 'button', button: event.button, pressed: false}));
  element.addEventListener('contextmenu', event => event.preventDefault());
  element.addEventListener('wheel', event => {
    event.preventDefault();
    const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? element.clientHeight : 1; // lines, pages
    worker.postMessage({type: 'wheel', dx: event.deltaX * unit, dy: event.deltaY * unit});
  }, {passive: false});
  const key = pressed => event => {
    event.preventDefault();
    worker.postMessage({type: 'key', code: event.code, pressed, shift: event.shiftKey, ctrl: event.ctrlKey,
                        alt: event.altKey, meta: event.metaKey, capsLock: event.getModifierState('CapsLock')});
  };
  element.addEventListener('keydown', key(true));
  element.addEventListener('keyup', key(false));
  element.focus();
}
function screenSize() {
  const element = document.getElementById('screen');
  return {width: Math.max(1, Math.round(element.clientWidth)), height: Math.max(1, Math.round(element.clientHeight)),
          ratio: devicePixelRatio || 1};
}

// A canvas of the screen's, handed to the worker, its size the screen's in device pixels.
function offscreen(element) {
  const canvas = element.transferControlToOffscreen();
  const {width, height, ratio} = screenSize();
  canvas.width = Math.round(width * ratio), canvas.height = Math.round(height * ratio);
  return canvas;
}

// The worker's screen was lost: a new canvas in the old one's place (the old one keeps its context).
function newCanvas() {
  const element = document.createElement('canvas');
  document.querySelector('#screen > canvas').replaceWith(element);
  const canvas = offscreen(element);
  worker.postMessage({type: 'canvas', canvas}, [canvas]);
}

// For the test only (tests/web/page.mjs): loses the desktop's screen as a browser would (screen.mjs,
// `lose`), to see it go on with the next way of drawing.
globalThis.vmiaLoseScreen = () => worker.postMessage({type: 'lose-screen'});

// For the test (tests/web): the terminal's text, as a person reads it; and vmiaAot, what became of
// the code made ahead of time (worker.mjs).
globalThis.vmiaScreen = () => {
  const buffer = terminal.buffer.active, lines = [];
  for (let i = 0; i < buffer.length; ++i) lines.push(buffer.getLine(i).translateToString(true));
  return lines.join('\n').replace(/\n+$/, '');
};
globalThis.vmiaSize = () => ({cols: terminal.cols, rows: terminal.rows});
