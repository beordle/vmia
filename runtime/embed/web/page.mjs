// The page (refactor/39-terminals.md, section 6): a terminal (xterm.js, runtime/third_party/xterm)
// on the main thread, vmia in a dedicated Web Worker (worker.mjs). The worker runs a login shell on
// the guest's console; what the guest writes comes here as bytes, and what is typed, pasted or
// resized goes there. Nothing of vmia runs on this thread, so a busy guest never stalls the page.
//
// With ?gui (or ?gui=COMMAND, words split at spaces) the page is a desktop instead
// (refactor/40-display.md): the guest runs COMMAND (by default a weston desktop) with a Wayland
// compositor, and its windows are drawn on a canvas that the worker draws on itself. Pointer, wheel,
// fingers and keys go to the worker; the terminal shows what the guest writes. ?gui-settings=SETTINGS
// is --gui=SETTINGS: screen=WxH,wayland=off gives the guest a screen (/dev/fb0) and a touchscreen
// over it instead of a Wayland display (refactor/40-display.md, section 8). ?screen=webgl2 or 2d asks
// for that way of drawing first (else WebGPU, then WebGL2, then a 2D canvas). When the way it draws
// is lost (a WebGPU device, a WebGL2 context), the worker asks for a new canvas (`need-canvas`) and
// draws on it the next way: the input is taken on #screen, the canvas's container, which stays.
//
// Save and Load (section 6.5 of the same): Save takes a live snapshot of the instance, the same one
// `vmia snapshot` writes natively, and downloads it as a file (session.vmia-snap);
// Save & stop then ends the guest, as `vmia snapshot --exit` does. Load (a file picked, or dropped
// on the page) restores a snapshot, the page's or one a native vmia took, in place of the session,
// with its terminal. The line under the bar (#hint) says how to go on natively: `vmia restore FILE`,
// which fetches the root file system from where the snapshot says it is published (--root-source).
// Share link (section 6.7) uploads the snapshot to the site's /s (cloudflare/snapshots.mjs) after a
// one-line notice, and gives a link to this page with ?restore=URL: opening it restores the session
// in the visitor's browser, the page being the sandbox; the native one-liners beside it are for one's
// own sessions. ?restore=URL loads as Load does (the whole snapshot fetched, an eager restore);
// ?restore=URL&lazy=1 is the older restore that reads it lazily with range requests.
// Push Back (?push=URL) uploads the snapshot to a server instead (refactor/11-snapshot.md).
//
// A site that is one program's own says so (site.json's `app`), and the page is then that program's:
// no bar, no terminal, its window as large as the page (app.mjs). ?view=desktop is the page as above,
// with the same program in it.
//
// With ?gpu the guest has a GPU (vmia run --gpu; refactor/41-gpu.md): /dev/dri/renderD128, its
// rendering on the worker's WebGL2.
import {Terminal} from './vendor/xterm/xterm.mjs';
import {FitAddon} from './vendor/xterm/addon-fit.mjs';
import {WebAudioPlayer} from './audio.mjs';
import {AppView, startOf} from './app.mjs';
import {RangeBlocks} from './js/blocks.mjs';

// What the page takes from the site it is on (tools/build_web.sh writes it).
const site = await fetch('site.json', {cache: 'no-cache'}).then(r => (r.ok ? r.json() : {})).catch(() => ({}));
// What is asked for: the page's address, over what the program's way in says.
const {start, query} = site.app ? startOf(site.app, location.search) : {start: null, query: new URLSearchParams(location.search)};
const asApp = Boolean(site.app) && query.has('gui') && query.get('view') !== 'desktop';

const status = document.getElementById('status');
const pushBackBtn = document.getElementById('pushBackBtn');
const saveBtn = document.getElementById('saveBtn');
const shareBtn = document.getElementById('shareBtn');
const sharePanel = document.getElementById('share');
const saveStopBtn = document.getElementById('saveStopBtn');
const loadBtn = document.getElementById('loadBtn');
const loadFile = document.getElementById('loadFile');
const hint = document.getElementById('hint');

// The banner at the top (not on the desktop), for someone who has never heard of vmia: one line of
// what this is, the project's repository and how it works (its README), as the site names it
// (site.json's repo, tools/build_web.sh --repo; no links when it names none), put in once site.json
// is read; the examples join it below. What the buttons do is in their titles, and how to go on
// natively behind Run locally (#hint), not on the screen.
const intro = document.getElementById('intro');
const tag = (name, props = {}, ...children) => {
  const element = Object.assign(document.createElement(name), props);
  element.append(...children);
  return element;
};
if (intro && !query.has('gui')) {
  intro.append(tag('span', {className: 'lede'}, tag('b', {}, 'Linux in your browser tab.'),
    ' Save it, share a link, or open it again on your laptop.'));
  intro.hidden = false;
}
const linkRepo = repo => {
  if (!intro || intro.hidden || typeof repo !== 'string' || !/^https:\/\/[^\s]+$/.test(repo)) return;
  const link = (text, href) => tag('a', {href, textContent: text, target: '_blank', rel: 'noopener'});
  intro.querySelector('.lede')?.after(tag('span', {className: 'links'},
    link(/^https:\/\/github\.com\//.test(repo) ? 'GitHub' : 'Source', repo), link('How it works', `${repo}#readme`)));
};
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
const gui = query.has('gui')
  ? (query.get('gui') || '/usr/bin/weston --backend=wayland --renderer=pixman --fullscreen').split(' ').filter(Boolean)
  : null;
// Auto-detect GPU by default (WebGPU -> WebGL2 -> none). ?gpu=0 or ?gpu=off disables it;
// ?gpu=webgpu or ?gpu=webgl2 pins the backend.
const gpuParam = query.get('gpu');
const gpu = (gpuParam === '0' || gpuParam === 'off' || gpuParam === 'false') ? null : (gpuParam || 'auto');
// The guest has a sound card (audio.mjs); ?audio=off: none.
const audioPlayer = ['0', 'off', 'false'].includes(query.get('audio')) ? null : new WebAudioPlayer();
globalThis.vmiaAudio = audioPlayer;
// ?restore=URL: a shared session (or any snapshot an http(s) URL serves), loaded as Load loads a
// file; with &lazy=1 restored lazily over range requests instead, while the rest of it comes
// (?whole=off: only as it is used; worker.mjs).
const restoreParam = query.get('restore') || undefined;
const restoreLazily = Boolean(restoreParam) && query.get('lazy') === '1';
const restoreUrl = restoreLazily ? restoreParam : undefined;
const restoreLink = restoreLazily ? undefined : restoreParam;
const postcopyUrl = query.get('postcopy') || undefined;
const liveMigrated = Boolean(restoreUrl || postcopyUrl);
const fit = new FitAddon();
terminal.loadAddon(fit);
terminal.open(document.getElementById('terminal'));
if (liveMigrated) terminal.options.convertEol = true;
fit.fit();

// The page as one program's own (app.mjs), which the terminal then is the log of.
const app = asApp ? new AppView(site.app, start, {
  audio: audioPlayer, screen: document.getElementById('screen'),
  log: {element: document.getElementById('terminal'), shown: () => fit.fit()},
}) : null;
if (app) document.getElementById('terminal').hidden = true;

// The worker of the session: a new one for each Load (an instance runs once, vmia.mjs).
let worker = null;
// The worker did not start: its own word when a module of it failed to load ('fatal', worker.mjs),
// or an error event before it said it started ('started'). An error event after that is one
// exception of a session that goes on, and is only said. For tests/web/page.mjs too: its waits fail
// at once on vmiaWorkerFailed.
let workerStarted = false;
function workerFailed(text) {
  say(`vmia: ${text}`, true);
  app?.failed(text);
  globalThis.vmiaWorkerFailed = text;
}

function newWorker() {
  worker?.terminate();
  worker = new Worker(new URL('worker.mjs', import.meta.url), {type: 'module'});
  worker.onmessage = fromWorker;
  if (audioPlayer) {
    const port = audioPlayer.connect();
    worker.postMessage({type: 'audio', port}, [port]);
  }
  workerStarted = false;
  worker.onerror = event => {
    if (workerStarted) say(`vmia: ${event.message || 'an error in the worker'}`, true);
    else workerFailed(event.message || 'the worker failed to start');
  };
  return worker;
}
newWorker();
const encoder = new TextEncoder();

// Keys and pastes (xterm.js gives both as onData, a paste bracketed when the guest asked for it).
// A live-migrated process is taken to use pipe stdin/stdout (a native `vmia run` without -t; a
// snapshot does keep a pseudo-terminal, refactor/11-snapshot.md), so in ?restore= mode translate
// CR to LF and locally echo lines to the terminal.
let pipeLine = '';
let pipeMode = liveMigrated; // also a loaded program that was saved with pipes, not a terminal
terminal.onData(text => {
  if (!pipeMode) {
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

// Save and Load (see the top): whether a session runs that Save can take and Load would replace,
// and whether a save is out.
let live = false, saving = false;
const controls = () => {
  const can = live && !saving;
  if (saveBtn) saveBtn.disabled = saveStopBtn.disabled = !can;
  if (shareBtn) shareBtn.disabled = !can || Boolean(gui); // a link does not say that there is a desktop
  if (loadBtn) loadBtn.disabled = saving || Boolean(gui);
};
const SAVED_NAME = 'session.vmia-snap';
const mib = bytes => `${(bytes / 1048576).toFixed(bytes < 10485760 ? 1 : 0)} MiB`;
// How to go on natively with what was saved here: behind Run locally (#localBtn), not on the screen.
const code = text => Object.assign(document.createElement('code'), {textContent: text});
const localBtn = document.getElementById('localBtn');
const showHint = () => {
  if (!hint || gui) return;
  hint.replaceChildren(
    tag('p', {}, 'Go on with a session on your own computer: install vmia (Linux and macOS ',
      code(`curl -fsSL ${new URL('install.sh', location.href).href} | sh`), ', Windows PowerShell ',
      code(`irm ${new URL('install.ps1', location.href).href} | iex`), '), click Download, then run ',
      code(`vmia restore ${SAVED_NAME}`), '.'),
    tag('p', {}, 'Open file… (or a file dropped on the page) takes a saved session back, or a native ',
      code('vmia snapshot'), ' from any host; a Linux or Wasm32 program (a static or musl x86-64/AArch64 ELF or .wasm file) runs in the shell.'));
};
showHint();
localBtn?.toggleAttribute('hidden', Boolean(gui));
localBtn?.addEventListener('click', () => {
  hint.hidden = !hint.hidden;
  localBtn.setAttribute('aria-expanded', String(!hint.hidden));
  fit.fit();
});
function saved(data) {
  saving = false;
  if (sharing) return upload(data);
  const name = SAVED_NAME;
  const url = URL.createObjectURL(data.blob);
  const link = Object.assign(document.createElement('a'), {href: url, download: name});
  document.body.append(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 60000);
  globalThis.vmiaLastSaved = {name, size: data.size, ms: data.ms, stop: data.stop};
  if (data.stop) {
    worker.terminate();
    live = false;
    terminal.write(`\r\n\x1b[2m[saved to ${name} and stopped]\x1b[0m\r\n`);
    say(`Saved ${name} (${mib(data.size)}) and stopped. Open it here (Open file…) or on your computer (Run locally), or reload for a new shell.`);
  } else {
    say(`Saved ${name} (${mib(data.size)}, ${data.ms.toFixed(0)} ms); the session goes on.`);
    if (!gui) terminal.focus();
  }
  controls();
}
function save(stop) {
  saving = true;
  sharing = false;
  controls();
  say(stop ? 'Saving the session, then stopping it…' : 'Saving the session…');
  worker.postMessage({type: 'save', stop});
}

// Share link (section 6.7): the notice first, then a live snapshot (the session goes on), uploaded to
// the site's /s; the link opens this page with ?restore=URL, the session restored in that browser.
const SHARED = new URL('s', location.href).href;
let sharing = false;
function share() {
  // Everyone who opens a link resumes the same memory: a random-number generator a program keeps
  // there goes on from the same state in each (refactor/90-known-defects.md: a restore does not wipe
  // MADV_WIPEONFORK memory, nor reseed such generators).
  const notice = 'Share this session? Its snapshot holds the whole memory of the programs in it: what you typed, ' +
    'and any secrets in it. Anyone with the link can open it for 7 days, and everyone who opens it goes on from ' +
    'the same state, its programs\' random-number generators included (the same numbers for everyone).';
  if (!confirm(notice)) return;
  saving = sharing = true;
  controls();
  say('Saving the session to share it…');
  worker.postMessage({type: 'save', stop: false});
}
async function upload(data) {
  say(`Uploading the session (${mib(data.size)})…`);
  let answer;
  const began = performance.now();
  try {
    const response = await fetch(SHARED, {method: 'POST', body: data.blob, headers: {'content-type': 'application/octet-stream'}});
    const text = await response.text();
    if (response.status !== 201) throw new Error(`${response.status} ${text.trim() || response.statusText}`);
    answer = JSON.parse(text);
  } catch (error) {
    sharing = false;
    controls();
    globalThis.vmiaLastShared = {error: error.message};
    say(`vmia: the session was not shared: ${error.message}. Download still works.`, true);
    if (!gui) terminal.focus();
    return;
  }
  sharing = false;
  controls();
  globalThis.vmiaLastShared = {...answer, ms: data.ms, uploadMs: performance.now() - began};
  showShared(answer);
  say(`Shared (${mib(data.size)}): copy the link below. This session goes on here.`);
  if (!gui) terminal.focus();
}
// The link, Copy, Delete now, and the native one-liners for one's own sessions.
function showShared({link, url, token, expires}) {
  if (!sharePanel) return;
  const input = Object.assign(document.createElement('input'), {value: link, readOnly: true, id: 'shareLink'});
  input.addEventListener('focus', () => input.select());
  const copy = Object.assign(document.createElement('button'), {className: 'btn', textContent: 'Copy'});
  copy.addEventListener('click', async () => {
    try {
      await navigator.clipboard.writeText(link);
      copy.textContent = 'Copied';
    } catch {
      input.select();
      copy.textContent = 'Press Ctrl+C';
    }
  });
  const remove = Object.assign(document.createElement('button'), {className: 'btn', textContent: 'Delete now', id: 'shareDelete'});
  remove.addEventListener('click', async () => {
    remove.disabled = true;
    const response = await fetch(url, {method: 'DELETE', headers: {authorization: `Bearer ${token}`}}).catch(error => ({status: 0, statusText: error.message}));
    if (response.status === 204 || response.status === 404) {
      sharePanel.replaceChildren(`Deleted: ${url} no longer opens.`);
      globalThis.vmiaLastShared = {...globalThis.vmiaLastShared, deleted: true};
    } else {
      remove.disabled = false;
      say(`vmia: not deleted: ${response.status} ${response.statusText}`, true);
    }
  });
  const origin = new URL('.', location.href).href;
  sharePanel.replaceChildren('Link: ', input, ' ', copy, ' ', remove,
    tag('span', {className: 'note', textContent: ` Anyone with it can open this session in their browser until ${new Date(expires).toLocaleString()}.`}),
    tag('details', {}, tag('summary', {}, 'Open it on your computer'),
      'Linux, macOS ', code(`curl -fsSL ${origin}install.sh | sh -s -- --restore ${url}`),
      ' Windows (PowerShell) ', code(`& ([scriptblock]::Create((irm ${origin}install.ps1))) -Restore ${url}`),
      ' or, with vmia there, ', code(`vmia restore ${url}`),
      tag('span', {className: 'note', textContent: ': a native restore runs the program as you, with your files; open only links you made.'})));
  sharePanel.hidden = false;
}
// An ELF file (dropped, picked, or an example): what it is, from its header. {machine} for one this
// page runs (x86-64, AArch64), else {problem}: a 32-bit or big-endian file, another machine, or a
// program linked against glibc (PT_INTERP names ld-linux), which Alpine's musl root cannot run.
function elfInfo(bytes) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  if (bytes.length < 64) return {problem: 'is too short for an ELF file'};
  if (bytes[4] !== 2 || bytes[5] !== 1) return {problem: 'is a 32-bit or big-endian ELF file: this page runs 64-bit x86-64 and AArch64 programs'};
  const machines = {62: 'x86-64', 183: 'AArch64'};
  const machine = machines[view.getUint16(18, true)];
  if (!machine) return {problem: `is an ELF file for machine ${view.getUint16(18, true)}: this page runs x86-64 and AArch64 programs`};
  const phoff = Number(view.getBigUint64(32, true)), size = view.getUint16(54, true), count = view.getUint16(56, true);
  let interp = '';
  for (let i = 0; i < count; ++i) {
    const at = phoff + i * size;
    if (at + 56 > bytes.length || view.getUint32(at, true) !== 3) continue; // PT_INTERP
    const offset = Number(view.getBigUint64(at + 8, true)), length = Number(view.getBigUint64(at + 32, true));
    if (offset + length <= bytes.length) interp = new TextDecoder().decode(bytes.subarray(offset, offset + length)).replace(/\0+$/, '');
  }
  if (/ld-linux/.test(interp))
    return {problem: `is linked against glibc (it asks for ${interp}), and this page's root file system is Alpine, ` +
      'which has musl, not glibc: build it static (-static) or against musl to run it here', machine, interp};
  return {machine, interp};
}

// Runs an ELF file in the session's shell: written to /tmp/NAME (mode 0755) and typed at the prompt
// (worker.mjs, drop_file). A file this page cannot run says why, on the terminal too.
async function runWasm(name, bytes) {
  const refuse = text => {
    terminal.write(`\r\n\x1b[31mvmia: ${text}\x1b[0m\r\n`);
    say(`vmia: ${text}`, true);
    globalThis.vmiaRan = {name, error: text};
  };
  if (!live || pipeMode || gui) return refuse(`${name}: there is no shell to run it in: reload the page for one`);
  globalThis.vmiaRan = {name, machine: 'wasm32', interp: null};
  say(`Running /tmp/${name} (Wasm32 native)`);
  worker.postMessage({type: 'drop_file', name, bytes: bytes.buffer, autoRun: true}, [bytes.buffer]);
  terminal.focus();
}

async function runElf(name, bytes) {
  const info = elfInfo(bytes);
  const refuse = text => {
    terminal.write(`\r\n\x1b[31mvmia: ${text}\x1b[0m\r\n`);
    say(`vmia: ${text}`, true);
    globalThis.vmiaRan = {name, error: text};
  };
  if (info.problem) return refuse(`${name} ${info.problem}`);
  if (!live || pipeMode || gui) return refuse(`${name}: there is no shell to run it in: reload the page for one`);
  const kind = `${info.machine}, ${info.interp ? `dynamic (${info.interp})` : 'static'}`;
  globalThis.vmiaRan = {name, machine: info.machine, interp: info.interp};
  say(`Running /tmp/${name} (${kind})`);
  worker.postMessage({type: 'drop_file', name, bytes: bytes.buffer, autoRun: true}, [bytes.buffer]);
  terminal.focus();
}

// The examples the page was built with (tools/build_web.sh): buttons in the banner.
fetch('examples/examples.json', {cache: 'no-cache'}).then(r => (r.ok ? r.json() : [])).catch(() => []).then(list => {
  if (!intro || intro.hidden || !list.length) return;
  const labels = {x86_64: 'x86-64', aarch64: 'AArch64'};
  const tryOne = tag('span', {className: 'try', title: 'A small Linux program, run in the shell below'}, 'Run a program:');
  intro.append(tryOne);
  for (const example of list) {
    const button = Object.assign(document.createElement('button'), {className: 'btn example',
      textContent: `${example.name} (${labels[example.arch] ?? example.arch})`});
    button.dataset.file = example.file;
    button.addEventListener('click', async () => {
      const response = await fetch(new URL(`examples/${example.file}`, location.href));
      if (!response.ok) return say(`vmia: examples/${example.file}: ${response.status}`, true);
      await runElf(example.file, new Uint8Array(await response.arrayBuffer()));
    });
    tryOne.append(button);
  }
});

// Load: a snapshot in place of the session (asked first while one runs), with a new worker; an ELF
// file runs in the session instead.
async function load(file, {ask = true, label = file?.name} = {}) {
  if (!file) return;
  const head = new Uint8Array(await file.slice(0, 4).arrayBuffer());
  const isElf = head[0] === 0x7f && head[1] === 0x45 && head[2] === 0x4c && head[3] === 0x46;
  const isWasm = head[0] === 0x00 && head[1] === 0x61 && head[2] === 0x73 && head[3] === 0x6d;
  if (isElf) {
    const name = file.name.replace(/[^A-Za-z0-9._-]/g, '_') || 'program';
    return runElf(name, new Uint8Array(await file.arrayBuffer()));
  }
  if (isWasm) {
    const name = file.name.replace(/[^A-Za-z0-9._-]/g, '_') || 'program.wasm';
    return runWasm(name, new Uint8Array(await file.arrayBuffer()));
  }
  if (ask && live && !confirm(`Replace the running session with ${file.name}?`)) return;
  saving = false;
  live = false;
  controls();
  newWorker();
  terminal.reset();
  pipeMode = false;
  pipeLine = '';
  terminal.options.convertEol = false;
  globalThis.vmiaLoaded = undefined;
  say(`Loading ${label}…`);
  // The same GPU and audio as a shell started here: a session saved with a driver file open
  // reopens it by path, which only an instance with the GPU's drivers has.
  worker.postMessage({type: 'start', load: file, loadName: label, size: {cols: terminal.cols, rows: terminal.rows},
                      gpu, ...settings, restore: undefined, postcopy: undefined});
}
saveBtn?.addEventListener('click', () => save(false));
shareBtn?.addEventListener('click', share);
saveStopBtn?.addEventListener('click', () => save(true));
loadBtn?.addEventListener('click', () => loadFile.click());
loadFile?.addEventListener('change', () => {
  const file = loadFile.files?.[0];
  loadFile.value = '';
  load(file);
});
// A file dropped anywhere on the page is loaded (the desktop takes no drops).
addEventListener('dragover', event => {
  if (gui || !event.dataTransfer?.types?.includes('Files')) return;
  event.preventDefault();
  document.body.classList.add('dragover');
});
addEventListener('dragleave', () => document.body.classList.remove('dragover'));
addEventListener('drop', event => {
  document.body.classList.remove('dragover');
  if (gui || !event.dataTransfer?.files?.length) return;
  event.preventDefault();
  load(event.dataTransfer.files[0]);
});

const aotPill = document.getElementById('aotPill');
aotPill?.addEventListener('click', () => {
  if (!worker || aotPill.classList.contains('busy')) return;
  aotPill.classList.add('busy');
  aotPill.textContent = '⚡ Deep optimizing (Tier-2)…';
  worker.postMessage({type: 'optimize_now'});
});

const installBtn = document.getElementById('installBtn');
const installCard = document.getElementById('installCard');
const installTitle = document.getElementById('installTitle');
const installPct = document.getElementById('installPct');
const installFill = document.getElementById('installFill');
const installDetail = document.getElementById('installDetail');
const installReloadBtn = document.getElementById('installReloadBtn');
const installClearBtn = document.getElementById('installClearBtn');
const installCloseBtn = document.getElementById('installCloseBtn');
let installState = {available: false, installed: false, size: 0, busy: false};

function renderInstallBtn() {
  if (!installBtn) return;
  installBtn.hidden = !installState.available;
  installBtn.disabled = !live || installState.busy;
  installBtn.classList.toggle('installed', installState.installed && !installState.busy);
  installBtn.classList.toggle('busy', installState.busy);
  if (installState.busy) {
    installBtn.textContent = '📦 Installing…';
  } else if (installState.installed) {
    installBtn.textContent = `⚡ Installed (${mib(installState.size)})`;
    installBtn.title = 'App installed in OPFS (AOT + warm snapshot). Click to re-capture & optimize, or manage cache.';
  } else {
    installBtn.textContent = '📦 Install';
    installBtn.title = 'Install app to browser OPFS: pre-compile AOT modules + save warm snapshot for ~2s instant-boot';
  }
}

installBtn?.addEventListener('click', () => {
  if (!worker || !live || installState.busy) return;
  installState.busy = true;
  renderInstallBtn();
  if (installCard) {
    installCard.hidden = false;
    installTitle.textContent = 'Installing & Optimizing App…';
    installPct.textContent = '5%';
    installFill.style.width = '5%';
    installDetail.textContent = 'Compiling hot AOT regions & preparing warm snapshot…';
    installReloadBtn.hidden = true;
    installClearBtn.hidden = true;
  }
  worker.postMessage({type: 'install_app'});
});
installReloadBtn?.addEventListener('click', () => location.reload());
installClearBtn?.addEventListener('click', () => {
  worker?.postMessage({type: 'uninstall_app'});
  if (installCard) installCard.hidden = true;
});
installCloseBtn?.addEventListener('click', () => {
  if (installCard) installCard.hidden = true;
});

function handleInstallProgress(data) {
  globalThis.vmiaInstallProgress = data;
  if (!installCard) return;
  installCard.hidden = false;
  const pct = Math.max(0, Math.min(100, Number(data.pct) || 0));
  installPct.textContent = `${pct}%`;
  installFill.style.width = `${pct}%`;
  installDetail.textContent = data.detail || '';
  if (data.phase === 'done') {
    installState.busy = false;
    installTitle.textContent = data.snapSaved ? '⚡ App Installed (Instant-Boot Ready)' : '⚡ AOT Optimized (OPFS)';
    installReloadBtn.hidden = !data.snapSaved;
    installClearBtn.hidden = !data.snapSaved;
    renderInstallBtn();
  } else if (data.phase === 'error') {
    installState.busy = false;
    installTitle.textContent = 'Install Failed';
    installReloadBtn.hidden = true;
    installClearBtn.hidden = !installState.installed;
    renderInstallBtn();
  }
}

function updateAotPill(info) {
  if (!aotPill || !info || !info.enabled) return;
  const c = info.counts || {aot: 0, interpreted: 0};
  const total = (c.aot || 0) + (c.interpreted || 0);
  const pct = total > 0 ? ((c.aot / total) * 100).toFixed(1) : '0.0';
  const built = (info.made?.built || 0) + (info.made?.kept || 0);
  const sup = info.superBuilt || 0;
  aotPill.hidden = false;
  if (info.busySuper) {
    aotPill.classList.add('busy');
    aotPill.textContent = `⚡ Deep optimizing (Tier-2)… ${pct}%`;
  } else if (info.pending) {
    aotPill.classList.add('busy');
    aotPill.textContent = `⚡ Optimizing… ${built} mods · ${pct}%`;
  } else if (total > 0 || built > 0) {
    aotPill.classList.remove('busy');
    aotPill.textContent = sup
      ? `⚡ Optimized (T2×${sup} · ${pct}%)`
      : `⚡ Optimized (${built} mods · ${pct}%)`;
  }
}

let ioHideTimer = null;
const ioPill = document.getElementById('io-pill');
const ioLabel = ioPill?.querySelector('.label');
function updateIoPill({active, inflight, blocks}) {
  if (!ioPill || !ioLabel) return;
  clearTimeout(ioHideTimer);
  if (active && inflight > 0) {
    ioLabel.textContent = `Loading cold data (${inflight} req · ${blocks} MiB)…`;
    ioPill.classList.add('visible');
  } else {
    ioHideTimer = setTimeout(() => ioPill.classList.remove('visible'), 180);
  }
}

function fromWorker({data}) {
  switch (data.type) {
  case 'trail':
    step(data.text, data.replace);
    break;
  case 'output': terminal.write(data.bytes); break;
  case 'status': say(data.text); break;
  case 'waiting':
    if (data.text) {
      say(data.text);
      step(data.text);
    }
    app?.waiting(Boolean(data.text));
    break;
  case 'coming': // null: not all of the snapshot comes, only what is used
    globalThis.vmiaComing = data.blocks && new RangeBlocks(data.blocks);
    app?.coming(globalThis.vmiaComing);
    break;
  case 'io': updateIoPill(data); break;
  case 'frames': app?.frames(data.frames); break;
  case 'started': workerStarted = true; break;
  case 'fatal': workerFailed(data.text); break;
  case 'ready':
    say(data.text);
    if (data.screen) globalThis.vmiaDrawnWith = data.screen;
    if (pushBackBtn) pushBackBtn.disabled = false;
    live = true;
    if (data.restored) {
      // A program saved with pipes: the page ends its lines and echoes what is typed.
      pipeMode = !data.terminal;
      terminal.options.convertEol = pipeMode;
      globalThis.vmiaLoaded = {text: data.text, terminal: data.terminal};
    }
    controls();
    renderInstallBtn();
    if (!gui) terminal.focus();
    break;
  case 'saved': saved(data); break;
  case 'webview_cmd': handleWebviewCmd(data.json); break;
  case 'dropped': globalThis.vmiaRan = {...globalThis.vmiaRan, path: data.path}; break;
  case 'pushed':
    pushed();
    say(`Pushed snapshot (${(data.size / 1024).toFixed(0)} KiB) -> ${data.url}${data.path ? ` (${data.path})` : ''}`);
    globalThis.vmiaLastPushed = data;
    break;
  case 'exit':
    pushing = false;
    if (pushBackBtn) pushBackBtn.disabled = true;
    if (data.status === 125) app?.failed(); // vmia's own failure, which the log says
    else app?.ended();
    live = false;
    installState.busy = false;
    controls();
    renderInstallBtn();
    say(`The ${globalThis.vmiaLoaded ? 'loaded program' : 'shell'} ended with status ${data.status}. ` +
        'Open a saved session (Open file…), or reload the page for a new shell.');
    break;
  case 'error':
    // A push or a save that was refused (vmia: no snapshot: core's reason) can be tried again; the
    // session runs on. A load that failed says why on the terminal too: never a blank one.
    if (pushing) pushed();
    if (data.save) {
      saving = sharing = false;
      if (!gui) terminal.focus(); // the keys go back to the shell, which runs on
    }
    if (data.load) {
      live = false;
      terminal.write(`\x1b[31m${data.text}\x1b[0m\r\n`);
      globalThis.vmiaLoaded = {error: data.text};
    }
    if (data.over) app?.failed(data.text);
    controls();
    say(data.text, true);
    break;
  case 'need-canvas': newCanvas(); break;
  case 'drawn-with':
    say(data.text);
    globalThis.vmiaDrawnWith = data.kind;
    break;
  case 'aot':
    globalThis.vmiaAot = data.aot;
    updateAotPill(data.aot);
    break;
  case 'aot-training':
    aotTraining?.[data.error ? 'reject' : 'resolve'](data.error ? new Error(data.error) : data.training);
    aotTraining = null;
    break;
  case 'install_state':
    installState = {...installState, available: Boolean(data.available), installed: Boolean(data.installed), size: data.size || 0};
    globalThis.vmiaInstallState = data;
    renderInstallBtn();
    break;
  case 'install_progress':
    handleInstallProgress(data);
    break;
  }
}

// The guest's network (refactor/40-wisp.md) goes through a Wisp relay: the site's default, which
// site.json names when the page was built with one (tools/build_web.sh --wisp), or ?wisp=wss://RELAY/
// in its place; ?wisp=off: none. Without either the guest has no network. Only ws: and wss: URLs
// are taken. ?dns=RULES is the shell's --dns (core/net/dns.h), in place of the relay's default.
// The site's own relay takes a ticket the site mints (site.json's ticket, /ticket; 40-wisp.md 7.2):
// the worker's Wisp client fetches one for each WebSocket. Another relay (?wisp=) gets none.
linkRepo(site.repo);
const wisp = query.has('wisp') ? query.get('wisp') : site.wisp;
const relay = typeof wisp === 'string' && /^wss?:\/\/[^\s]+$/i.test(wisp) ? wisp : undefined;
// The page's root file system, where it is published: its content-addressed name (site.json's pack,
// tools/build_web.sh) where the site has one. A snapshot records it (worker.mjs, --root-source) so
// that a native `vmia restore` finds the very pack it was taken on, also after the site was built
// again (refactor/39-terminals.md, section 6.3). The worker loads rootfs.pack, the same file in a
// build (a hard link), as before: given this URL instead, WebKit's threaded restores hung at times.
const packUrl = new URL(typeof site.pack === 'string' ? site.pack : 'rootfs.pack', location.href).href;
const ticket = relay && relay === site.wisp && typeof site.ticket === 'string' ? new URL(site.ticket, location.href).href : undefined;
const dns = query.get('dns') || undefined;
say('Starting Linux in this tab…');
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
// Push Back is there only with ?push= (index.html hides it until then).
if (pushBackBtn) pushBackBtn.hidden = !query.has('push');
if (pushBackBtn) {
  pushBackBtn.addEventListener('click', () => {
    pushBackBtn.disabled = true;
    pushing = true;
    say('Taking live snapshot and uploading to /cos/from-web.snap…');
    worker.postMessage({type: 'push_back', url: query.get('push') || '/cos/from-web.snap'});
  });
}

const settings = {isolated: self.crossOriginIsolated, wisp: relay, ticket, dns, aot: query.get('aot'), rootSource: packUrl, packed: site.packed,
                  preload: query.get('preload'), translate: query.get('translate'), mt: query.get('mt'), whole: query.get('whole'),
                  noWarm: query.get('noWarm') ?? query.get('nowarm'),
                  restore: restoreUrl, postcopy: postcopyUrl, lazyRoot: query.get('lazy-root') ?? query.get('lazyRoot')};
if (gui) startDesktop();
else if (restoreLink) openShared(restoreLink);
else worker.postMessage({type: 'start', gpu, cols: terminal.cols, rows: terminal.rows, ...settings});

// ?restore=URL (a Share link): the snapshot fetched whole, then loaded as a file is. What fails says
// why on the terminal: never a blank one.
async function openShared(link) {
  const fail = text => {
    terminal.write(`\x1b[31mvmia: ${text}\x1b[0m\r\n`);
    say(`vmia: ${text}`, true);
    globalThis.vmiaLoaded = {error: text};
  };
  let url;
  try {
    url = new URL(link, location.href);
  } catch {
    return fail(`${link} is not a URL`);
  }
  if (url.protocol !== 'https:' && url.protocol !== 'http:') return fail(`${link}: only http and https links restore`);
  say(`Fetching the shared session ${url.href}…`);
  let blob;
  try {
    const response = await fetch(url, {cache: 'no-store'});
    if (!response.ok) {
      const why = (await response.text().catch(() => '')).trim();
      return fail(`${url.href}: ${response.status}${why ? ` (${why})` : ''}: the link has expired, was deleted, or is wrong`);
    }
    blob = await response.blob();
  } catch (error) {
    return fail(`${url.href}: ${error.message}`);
  }
  const name = url.pathname.split('/').pop() || 'shared session';
  await load(new File([blob], name), {ask: false, label: 'a shared session'});
}

// Host-offloaded native browser <iframe> manager for guest WebView shims (EXT_VMIA_WEBVIEW).
const webviews = new Map();
const wvOrigin = {x: 0, y: 0};
let wvObscured = false;
let wvUserAgent = '';
const wvRegisteredHandlers = new Set();

function syncWebviewName(entry) {
  const scripts = [...entry.userScripts];
  for (const name of wvRegisteredHandlers) {
    const key = JSON.stringify(name);
    const alias = `if(window.webkit&&window.webkit.messageHandlers)window[${key}]=window.webkit.messageHandlers[${key}];`;
    if (!scripts.includes(alias)) scripts.unshift(alias);
  }
  const payload = JSON.stringify({
    vmiaWv: entry.id,
    ua: wvUserAgent,
    scripts,
  });
  entry.iframe.name = payload;
  try {
    if (entry.iframe.contentWindow) entry.iframe.contentWindow.name = payload;
  } catch {}
}

function applyWebviewRect(entry) {
  const st = entry.iframe.style;
  st.left = `${(entry.x || 0) + wvOrigin.x}px`;
  st.top = `${(entry.y || 0) + wvOrigin.y}px`;
  st.width = `${Math.max(0, entry.w || 0)}px`;
  st.height = `${Math.max(0, entry.h || 0)}px`;
  st.display = (entry.v && !wvObscured) ? 'block' : 'none';
}

function mapWebviewUri(uri) {
  if (!uri || uri === 'about:blank') return 'about:blank';
  if (uri.startsWith('file:')) {
    const rest = uri.replace(/^file:\/*/, '');
    return `/guest-fs/${rest}`;
  }
  return uri;
}

function getOrCreateWebview(id) {
  let entry = webviews.get(id);
  if (entry) return entry;
  const screen = document.getElementById('screen');
  if (!screen) return null;
  const iframe = document.createElement('iframe');
  iframe.className = 'vmia-webview';
  iframe.style.cssText = 'position:absolute;border:0;background:#fff;z-index:2;display:none;';
  entry = {id, iframe, loaded: false, pendingJs: [], userScripts: []};
  syncWebviewName(entry);
  function evalInWebview(iframe, req, code) {
    const win = iframe.contentWindow;
    if (!win) return;
    try {
      if (typeof win.__vmiaEval === 'function') { win.__vmiaEval(req, code); return; }
    } catch {}
    try { Window.prototype.postMessage.call(win, {type: 'vmia-wv-eval', req, code}, '*'); } catch {}
  }
  iframe.addEventListener('load', () => {
    entry.loaded = true;
    const queued = entry.pendingJs.splice(0);
    for (const q of queued) evalInWebview(iframe, q.req, q.code);
    worker?.postMessage({type: 'webview_event', json: JSON.stringify({op: 'load', id, ev: 3})});
  });
  screen.appendChild(iframe);
  webviews.set(id, entry);
  return entry;
}

function handleWebviewCmd(raw) {
  let cmd;
  try { cmd = JSON.parse(raw); } catch { return; }
  if (cmd.op === 'origin') {
    wvOrigin.x = cmd.x | 0;
    wvOrigin.y = cmd.y | 0;
    for (const entry of webviews.values()) applyWebviewRect(entry);
    return;
  }
  if (cmd.op === 'obscured') {
    wvObscured = Boolean(cmd.obscured);
    for (const entry of webviews.values()) applyWebviewRect(entry);
    return;
  }
  if (cmd.op === 'ua') {
    wvUserAgent = String(cmd.ua || '');
    for (const entry of webviews.values()) {
      syncWebviewName(entry);
      try {
        if (entry.loaded && typeof entry.iframe.contentWindow?.__vmiaSetUa === 'function') {
          entry.iframe.contentWindow.__vmiaSetUa(wvUserAgent);
        }
      } catch {}
    }
    return;
  }
  const id = cmd.id | 0;
  if (!id) return;
  if (cmd.op === 'create') {
    getOrCreateWebview(id);
  } else if (cmd.op === 'reg') {
    const entry = getOrCreateWebview(id);
    if (!entry || !cmd.name) return;
    const hname = String(cmd.name);
    wvRegisteredHandlers.add(hname);
    const key = JSON.stringify(hname);
    const alias = `if(window.webkit&&window.webkit.messageHandlers)window[${key}]=window.webkit.messageHandlers[${key}];`;
    for (const wv of webviews.values()) {
      syncWebviewName(wv);
      try { wv.iframe.contentWindow?.__vmiaEval?.(0, alias); } catch {}
    }
    if (!entry.userScripts.includes(alias)) {
      entry.userScripts.push(alias);
      if (!entry.loaded) entry.pendingJs.push({req: 0, code: alias});
    }
  } else if (cmd.op === 'add_script') {
    const entry = getOrCreateWebview(id);
    if (!entry) return;
    if (cmd.code) {
      entry.userScripts.push(cmd.code);
      syncWebviewName(entry);
      try { entry.iframe.contentWindow?.__vmiaEval?.(0, cmd.code); } catch {}
      if (!entry.loaded) entry.pendingJs.push({req: 0, code: cmd.code});
    }
  } else if (cmd.op === 'rect') {
    const entry = getOrCreateWebview(id);
    if (!entry) return;
    entry.x = cmd.x | 0;
    entry.y = cmd.y | 0;
    entry.w = cmd.w | 0;
    entry.h = cmd.h | 0;
    entry.v = cmd.v ? 1 : 0;
    applyWebviewRect(entry);
  } else if (cmd.op === 'load') {
    const entry = getOrCreateWebview(id);
    if (!entry) return;
    syncWebviewName(entry);
    const mapped = mapWebviewUri(cmd.uri || '');
    entry.loaded = false;
    entry.iframe.src = mapped;
  } else if (cmd.op === 'html') {
    const entry = getOrCreateWebview(id);
    if (!entry) return;
    syncWebviewName(entry);
    entry.loaded = false;
    entry.iframe.srcdoc = cmd.html || '';
  } else if (cmd.op === 'js') {
    const entry = getOrCreateWebview(id);
    if (!entry) return;
    const req = cmd.req || 0, code = cmd.code || '';
    if (entry.loaded && entry.iframe.contentWindow) {
      const win = entry.iframe.contentWindow;
      let ran = false;
      try { if (typeof win.__vmiaEval === 'function') { win.__vmiaEval(req, code); ran = true; } } catch {}
      if (!ran) {
        try { Window.prototype.postMessage.call(win, {type: 'vmia-wv-eval', req, code}, '*'); } catch {}
      }
    } else {
      entry.pendingJs.push({req, code});
    }
  } else if (cmd.op === 'destroy') {
    const entry = webviews.get(id);
    if (entry) {
      entry.iframe.remove();
      webviews.delete(id);
    }
  }
}

window.addEventListener('message', event => {
  const d = event.data;
  if (!d || typeof d !== 'object') return;
  if (d.type === 'vmia-wv-msg' && d.id) {
    worker?.postMessage({
      type: 'webview_event',
      json: JSON.stringify({op: 'msg', id: d.id, handler: String(d.handler || 'wx'), isObj: d.isObj ? 1 : 0, val: String(d.val || '')}),
    });
  } else if (d.type === 'vmia-wv-res' && d.req) {
    worker?.postMessage({
      type: 'webview_event',
      json: JSON.stringify({op: 'js_res', req: d.req, isObj: d.isObj ? 1 : 0, val: String(d.val || '')}),
    });
  }
});

// The desktop's canvas, handed to the worker, and the input on it.
function startDesktop() {
  document.body.classList.add('desktop');
  // The terminal shows what the guest writes to a pipe, not to a terminal: no tty turns its
  // line feeds into new lines.
  terminal.options.convertEol = true;
  fit.fit();
  const element = document.getElementById('screen');
  element.tabIndex = 0;
  const {width, height, ratio, zoom} = screenSize();
  const canvas = offscreen(element.querySelector('canvas'));
  const prefer = query.get('screen') ? [query.get('screen'), 'webgpu', 'webgl2', '2d'] : undefined;
  // ?gui-settings=SETTINGS: --gui=SETTINGS (run_spec.h's run_gui_parse), as screen=480x800,wayland=off
  // for a guest that draws on the instance's screen (/dev/fb0) and reads its touchscreen.
  const guiSettings = query.get('gui-settings') || undefined;
  worker.postMessage({type: 'start', gui, guiSettings, gpu, canvas, width, height, ratio, zoom, prefer, ...settings},
                     [canvas]);
  let resizeTimer = 0;
  new ResizeObserver(() => {
    clearTimeout(resizeTimer);
    resizeTimer = setTimeout(() => worker.postMessage({type: 'screen', ...screenSize()}), 50);
  }).observe(element);
  const at = event => {
    const rect = element.getBoundingClientRect();
    return {x: event.clientX - rect.left, y: event.clientY - rect.top};
  };
  // A finger of a touchscreen is a finger, each by its pointerId (desktop.mjs, `touch`); the mouse
  // and a pen are the pointer.
  const touch = (event, phase) => worker.postMessage({type: 'touch', id: event.pointerId, phase, ...at(event)});
  element.addEventListener('pointermove', event => {
    if (event.pointerType === 'touch') touch(event, 'move');
    else worker.postMessage({type: 'pointer', ...at(event)});
  });
  element.addEventListener('pointerleave', event => {
    if (event.pointerType !== 'touch') worker.postMessage({type: 'leave'});
  });
  element.addEventListener('pointerdown', event => {
    element.focus();
    element.setPointerCapture(event.pointerId);
    if (event.pointerType === 'touch') return touch(event, 'down');
    worker.postMessage({type: 'pointer', ...at(event)});
    worker.postMessage({type: 'button', button: event.button, pressed: true});
  });
  element.addEventListener('pointerup', event => {
    if (event.pointerType === 'touch') touch(event, 'up');
    else worker.postMessage({type: 'button', button: event.button, pressed: false});
  });
  element.addEventListener('pointercancel', event => {
    if (event.pointerType === 'touch') touch(event, 'cancel');
  });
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
  element.addEventListener('blur', () => worker.postMessage({type: 'keys_up'})); // no keyup comes from here on
  if (!app) element.focus();
}
function screenSize() {
  const element = document.getElementById('screen');
  return {width: Math.max(1, Math.round(element.clientWidth)), height: Math.max(1, Math.round(element.clientHeight)),
          ratio: devicePixelRatio || 1, zoom: asApp};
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

// For whoever makes a site: what the code made ahead of time that it ships is made from, of what ran
// here (vmia.mjs, aotTraining; tools/aot_page_image.sh). All of it with ?aot=train; else without what
// the images the page took hold.
let aotTraining = null;
globalThis.vmiaAotTraining = () => new Promise((resolve, reject) => {
  aotTraining = {resolve, reject};
  worker.postMessage({type: 'aot-training'});
});

// For the test (tests/web): the terminal's text, as a person reads it; and vmiaAot, what became of
// the code made ahead of time (worker.mjs).
globalThis.vmiaScreen = () => {
  const buffer = terminal.buffer.active, lines = [];
  for (let i = 0; i < buffer.length; ++i) lines.push(buffer.getLine(i).translateToString(true));
  return lines.join('\n').replace(/\n+$/, '');
};
globalThis.vmiaSize = () => ({cols: terminal.cols, rows: terminal.rows});
