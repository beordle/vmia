// The browser page in headless Chromium (tests/web/run.sh): a login shell comes up in the page's
// terminal, and what a person types, pastes and resizes reaches it, with the answers the same
// commands give natively; and the code made ahead of time (refactor/39-aot.md, section 10): on a
// first visit the shipped image's modules are fetched and most blocks run in them, what the
// interpreter ran is translated in the page; on a second the images the page made come from its store,
// the shipped modules from the browser's (tests/web/code_cache.mjs), nothing is translated again; and a busybox workload timed against
// `?aot=off`. Playwright drives the page; it is the machine's, not a dependency of vmia's
// (PLAYWRIGHT names its package directory). VMIA_TEST_ROOTFS gives the workload's native answer.
//
// The guest's network through a Wisp relay (refactor/40-wisp.md): a relay named with ?wisp= and its
// token; the site's own relay by default (site.json), admitted by a ticket from the site's /ticket
// (section 7.2); and that relay named with ?wisp=, without a ticket, refused (chromium only).
//
//   node tests/web/page.mjs PLAYWRIGHT_DIR SITE_DIR OUT_DIR [VMIA]
//
// Push Back (refactor/11-snapshot.md, "浏览器页面推回"): the page's shell, on its terminal and with
// the GPU's drivers mounted, is snapshotted in the page, the shell goes on there, and VMIA (a native
// vmia; without it this step says it skipped) restores the snapshot (`vmia restore`) and the shell
// goes on there too, with its variables, working directory, umask and terminal. A shell that holds
// a file of the drivers open is refused with core's reason.
//
// The desktop (?gui, refactor/40-display.md section 5) with each of the page's renderers: the
// guest's Wayland client tests/web/wl_window (at /usr/local/bin in SITE_DIR's root file system)
// shows its window, a click on it reaches it and changes its colour, keys reach it. And a screen that
// is lost (a WebGPU device, a WebGL2 context; page.mjs's test-only vmiaLoseScreen loses it as the
// browser would): the desktop goes on with the next way of drawing on a new canvas, the window drawn
// again from the frame it kept (the guest sends none), and clicks and keys still reach it.
//
// Save and Load (refactor/39-terminals.md section 6.5, 11-snapshot.md "根从哪里来"): Save downloads
// the page's shell as session.vmia-snap (a file of the GPU's drivers held open: refused with core's
// reason, the shell goes on), the shell goes on in the page, and VMIA restores the file with no
// --root and a VMIA_HOME of its own: it fetches the page's pack (rootfs-SHA256.pack) once, from where the
// snapshot says it is published, and the shell goes on there. Load takes the file back into the
// page, a file that is no snapshot (its reason on the terminal), and a snapshot VMIA took of the
// counter (tests/matrix/counter.c, /usr/local/bin/counter) at its second tick, which goes on in the
// page to DONE; and the counter saved with Save & stop in the page goes on natively: each tick
// once, none missing, none repeated, as tests/migrate/across.py checks it.
//
// The same session's link with &lazy=1: the shell goes on, and the page sees all of the snapshot come.
//
// Every case runs in each engine Playwright has here (chromium, firefox, webkit; ENGINES, a list
// separated by commas, picks some): an engine that is not installed says "ENGINE: skipped: ENGINE
// not installed". Each line names its engine and, for the shell, its mode (isolated or not).
//
// The instance's screen (?gui-settings=screen=WxH,wayland=off): tests/android/screen.c's
// framebuffer drawn on the page, the mouse a finger on its touchscreen, and two of the page's
// touches two fingers (instanceScreen says how).
//
// Exits 0 when every step passed, 1 when one failed; writes OUT_DIR/page.png,
// OUT_DIR/desktop-RENDERER.png, OUT_DIR/desktop-RENDERER-lost.png and OUT_DIR/screen.png
// (chromium's; other engines with their name before the file's).
import {spawn, spawnSync} from 'node:child_process';
import {createHash} from 'node:crypto';
import {existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {createServer as createHttp, request as requestHttp} from 'node:http';
import {join} from 'node:path';
import {inflateSync} from 'node:zlib';
import {pathToFileURL, fileURLToPath} from 'node:url';

const [playwrightDir, site, out, nativeVmia] = process.argv.slice(2);
const playwright = await import(pathToFileURL(join(playwrightDir, 'index.mjs')).href);
const serve = fileURLToPath(new URL('../../runtime/embed/web/serve.mjs', import.meta.url));
const {startServer: startRelay} = await import(new URL('../../runtime/embed/wisp/server.mjs', import.meta.url).href);

let failures = 0;
// The engine the cases run in now: the first word of each line.
let engine = 'chromium';
const ok = name => console.log(`web: ${engine}: ${name} ok`);
const failed = (name, why) => {
  console.log(`web: ${engine}: ${name}: ${why}`);
  ++failures;
};
const note = text => console.log(`web: ${engine}: ${text}`);

// The development server on a free port: its URL, and the process.
function startServer(extra) {
  const child = spawn(process.execPath, [serve, site, '--port', '0', ...extra], {stdio: ['ignore', 'pipe', 'inherit']});
  return new Promise((resolve, reject) => {
    let text = '';
    child.stdout.on('data', chunk => {
      text += chunk;
      const url = /(http:\/\/\S+\/)/.exec(text);
      if (url) resolve({url: url[1], child});
    });
    child.on('exit', code => reject(new Error(`serve.mjs exited with ${code}`)));
  });
}

// What is at `target`, through a server that counts what it is asked for of the modules made ahead of time.
// (The browser's cache is off while Playwright holds a page's requests, so they are counted here.)
async function countingModules(target) {
  const counted = {modules: 0};
  const server = createHttp((request, response) => {
    if (/^\/rootfs(-mt)?\.aot\.d\//.test(request.url)) ++counted.modules;
    const {host, ...headers} = request.headers;
    request.pipe(requestHttp(new URL(request.url, target), {method: request.method, headers}, answer => {
      response.writeHead(answer.statusCode, answer.headers);
      answer.pipe(response);
    }).on('error', () => response.destroy()));
  });
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  return Object.assign(counted, {url: `http://127.0.0.1:${server.address().port}/`, close: () => (server.closeAllConnections(), server.close())});
}

// Alpine's /etc/profile: \h:\w\$ , in /root. A prompt with nothing typed after it yet, and any.
const PROMPT = /^\S+:~# ?$/m;
const PROMPT_LINE = /^\S+:~# ?/;
const screen = page => page.evaluate(() => globalThis.vmiaScreen?.() ?? '');
// How many prompts the screen shows, and whether the shell waits at the last one.
const prompts = text => {
  const lines = text.split('\n');
  return lines.filter(line => PROMPT_LINE.test(line)).length - (PROMPT.test(lines[lines.length - 1]) ? 0 : 0.5);
};

// The page's worker did not start (page.mjs sets it): every wait below fails at once on it rather
// than at its end, so a page that cannot run costs seconds, not each wait's whole timeout.
const workerFailed = page => page.evaluate(() => globalThis.vmiaWorkerFailed);
function failFast(message) {
  return new Error(`the worker failed to start: ${message}`);
}

// page.waitForFunction that also ends, failed, when the worker fails to start.
async function waitForPage(page, predicate, arg, options) {
  const failed = page.waitForFunction(() => globalThis.vmiaWorkerFailed, null, options)
    .then(handle => handle.jsonValue(), () => new Promise(() => {}));
  const done = page.waitForFunction(predicate, arg, options);
  const first = await Promise.race([done.then(handle => ({handle})), failed.then(message => ({message}))]);
  if ('message' in first) {
    done.catch(() => {});
    throw failFast(first.message);
  }
  return first.handle;
}

async function waitFor(page, test, timeout, what) {
  const until = Date.now() + timeout;
  for (;;) {
    const text = await screen(page);
    if (test(text)) return text;
    const message = await workerFailed(page);
    if (message) throw failFast(message);
    if (Date.now() > until) throw new Error(`no ${what} in ${timeout / 1000} s; the screen:\n${text}`);
    await page.waitForTimeout(100);
  }
}

// Types `command` and Enter, and waits for the next prompt: what the command printed.
async function run(page, command, timeout = 60000) {
  // The shell has to be waiting: on a terminal just made empty (a loaded snapshot) its prompt is still to
  // come, and would be taken for the one after the command.
  await waitFor(page, text => PROMPT.test(text.slice(text.lastIndexOf('\n') + 1)), timeout, `prompt before ${command}`);
  const before = prompts(await screen(page));
  await page.keyboard.type(command);
  await page.keyboard.press('Enter');
  const text = await waitFor(page, text => prompts(text) > before, timeout, `prompt after ${command}`);
  const lines = text.split('\n');
  const end = lines.length - 1;
  let start = end - 1;
  while (start >= 0 && !lines[start].includes(command)) --start;
  return lines.slice(start + 1, end).join('\n');
}

async function expectOutput(page, name, command, want) {
  try {
    const got = await run(page, command);
    if (got === want) ok(name);
    else failed(name, `got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`);
  } catch (error) {
    failed(name, error.message);
  }
}

// What the page's content security policy refused (runtime/embed/web/cloudflare/headers.mjs, which
// serve.mjs sends as the Worker does): the browser's own report on the console, and the document's
// securitypolicyviolation events. Each engine's cases end with none (or say which).
const violations = [];
function watchPolicy(page) {
  page.on('console', message => {
    if (/Content.Security.Policy|Refused to (load|execute|compile|connect|create|frame|apply)/i.test(message.text()))
      violations.push(message.text());
  });
  return page.addInitScript(() => document.addEventListener('securitypolicyviolation',
    event => console.error(`Content Security Policy: ${event.violatedDirective} refused ${event.blockedURI}`)));
}

// A page of `url` with the shell's prompt on it, in `context` (default: a new one, which is its
// alone): {context, page, ms}, ms how long the prompt took from the page's start.
async function openShell(browser, url, name, context = null) {
  const own = !context;
  context ??= await browser.newContext({viewport: {width: 1000, height: 620}, deviceScaleFactor: 1});
  const page = await context.newPage();
  await watchPolicy(page);
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  // Load asks before it replaces a running session: yes.
  page.on('dialog', dialog => dialog.accept().catch(() => {}));
  const began = Date.now();
  await page.goto(url);
  try {
    await waitFor(page, text => Number.isInteger(prompts(text)) && prompts(text) > 0, 180000, 'prompt');
    ok(`${name}: prompt`);
  } catch (error) {
    failed(`${name}: prompt`, `${error.message}\n${errors.join('\n')}\nstatus: ${await page.textContent('#status')}`);
    await (own ? context : page).close();
    return null;
  }
  return {context, page, ms: Date.now() - began};
}

// ---- Code made ahead of time (refactor/39-aot.md, section 10) --------------------------------------

// What the page's worker says of it (worker.mjs): the shipped image's modules, where the modules
// came from, the images the page made, and how many blocks ran in each way.
const aotState = page => page.evaluate(() => globalThis.vmiaAot);

// Waits until the modules, which come while the shell already runs, are all compiled.
async function taken(page) {
  await waitForPage(page, () => globalThis.vmiaAot?.taken, null, {timeout: 60000});
  return aotState(page);
}

// Waits until what the interpreter ran was handed to the translator and came back: no request out
// for two of the worker's rounds (1 s each).
async function settle(page) {
  await page.waitForTimeout(2500);
  for (let quiet = 0, until = Date.now() + 60000; quiet < 2 && Date.now() < until;) {
    await page.waitForTimeout(1100);
    quiet = (await aotState(page)).pending ? 0 : quiet + 1;
  }
  return aotState(page);
}

// A busybox workload and its native answers: the digest of a file, and a loop of awk's.
const ROOTFS = process.env.VMIA_TEST_ROOTFS;
const WORKLOAD = "sha256sum /bin/busybox|cut -c1-16;awk 'BEGIN{for(i=0;i<4000;i++)s+=i*i%7;print s}'"; // one line
let workloadWant = null;
if (ROOTFS) {
  let sum = 0;
  for (let i = 0; i < 4000; ++i) sum += (i * i) % 7;
  workloadWant = `${createHash('sha256').update(readFileSync(join(ROOTFS, 'bin/busybox'))).digest('hex').slice(0, 16)}\n${sum}`;
}

// The workload in `page`: how long it took, from Enter to the next prompt.
async function workload(page, name) {
  const began = Date.now();
  const got = await run(page, WORKLOAD, 600000);
  const ms = Date.now() - began;
  if (got === workloadWant) ok(`${name}: workload (${ms} ms)`);
  else failed(`${name}: workload`, `got ${JSON.stringify(got)}, want ${JSON.stringify(workloadWant)}`);
  return ms;
}

const share = counts => counts.aot / Math.max(1, counts.aot + counts.interpreted);
// What ran since `before`: the shell's own start is the interpreter's, the modules being on their way.
const since = (counts, before) => ({aot: counts.aot - before.aot, interpreted: counts.interpreted - before.interpreted});
const percent = x => `${(100 * x).toFixed(2)}%`;

// What the first prompt waits for: the compressed root file system and not the plain one, and no module
// made ahead of time. The modules are held back here until the shell has answered; then they are let
// in, and the shell runs in them. And with no compressed pack to be had, rootfs.pack does.
// Chromium's alone: Playwright's routes are known to see a worker's requests there.
async function promptFirst(browser, url) {
  const context = await browser.newContext({viewport: {width: 1000, height: 620}, deviceScaleFactor: 1});
  try {
    const asked = [];
    let held = 0, release;
    const released = new Promise(resolve => release = resolve);
    await context.route(/\/rootfs\.(pack|gzpack)$/, route => {
      asked.push(new URL(route.request().url()).pathname);
      return route.continue();
    });
    await context.route(/\/rootfs\.aot\.d\//, async route => {
      ++held;
      await released;
      await route.continue();
    });
    const shell = await openShell(browser, url, 'prompt first', context);
    if (!shell) return;
    if (asked.join() === '/rootfs.gzpack') ok('prompt first: the root file system came compressed');
    else failed('prompt first: the root file system came compressed', asked.join() || 'nothing asked for');
    await expectOutput(shell.page, 'prompt first: a command without the modules', 'echo $((6*7))', '42');
    let state = await aotState(shell.page);
    if (held > 0 && state.shipped > 0 && !state.taken && state.modules.fetched === 0)
      ok(`prompt first: the shell runs while ${held} modules are on their way`);
    else failed('prompt first: the shell runs before the modules', JSON.stringify({held, state}));
    release();
    state = await taken(shell.page);
    const before = state.counts;
    await workload(shell.page, 'prompt first: with the modules');
    state = await settle(shell.page);
    const ran = since(state.counts, before);
    if (state.modules.fetched === state.shipped && !state.modules.failed && share(ran) > 0.95)
      ok(`prompt first: then in the modules (${percent(share(ran))} of the blocks)`);
    else failed('prompt first: then in the modules', JSON.stringify(state));
    await shell.page.close();

    await context.unroute(/\/rootfs\.(pack|gzpack)$/);
    await context.route(/\/rootfs\.gzpack$/, route => route.fulfill({status: 404, body: ''}));
    const plain = await openShell(browser, url, 'prompt first: no compressed pack', context);
    if (plain) await expectOutput(plain.page, 'prompt first: rootfs.pack in its place', 'cat /etc/alpine-release',
                                  readFileSync(join(ROOTFS, 'etc/alpine-release'), 'utf8').trim());
  } finally {
    await context.close();
  }
}

// Three visits of the page in one browser (one context: one IndexedDB, one cache), and one with ?aot=off.
async function aheadOfTime(browser, type, target) {
  const site = await countingModules(target), {url} = site;
  // A profile on disk, as a user's is: a context of `browser` caches in memory, where Chromium and WebKit
  // keep no response of some megabytes.
  const profile = mkdtempSync(join(out, 'profile-'));
  const context = await type.launchPersistentContext(profile, {viewport: {width: 1000, height: 620}, deviceScaleFactor: 1});
  try {
    // The first: the shipped image's modules are fetched; what the interpreter runs is translated here.
    const first = await openShell(browser, url, 'aot: first visit', context);
    if (!first) return;
    let state = await taken(first.page);
    if (state.shipped > 0 && state.modules.fetched === state.shipped && state.modules.fromStore === 0 && !state.modules.failed)
      ok(`aot: first visit fetched the ${state.shipped} shipped modules (prompt after ${first.ms} ms)`);
    else failed('aot: first visit', `modules ${JSON.stringify(state.modules)} of ${state.shipped}`);
    const firstMs = await workload(first.page, 'aot: first visit');
    state = await settle(first.page);
    const learned = state.counts.recorded;
    if (state.made.built > 0 && !state.made.failed)
      ok(`aot: translated in the page: ${state.made.blocks} blocks in ${state.made.built} images, ${state.made.translateMs.toFixed(0)} ms`);
    else failed('aot: translated in the page', JSON.stringify(state.made));
    if (share(state.counts) >= 0.95)
      ok(`aot: first visit mostly ahead of time: ${percent(share(state.counts))} of ${state.counts.aot + state.counts.interpreted} blocks`);
    else failed('aot: first visit mostly ahead of time', JSON.stringify(state.counts));
    await first.page.close();

    // The second: the images made here are there. What ran between blocks that had code by then
    // was not counted on its own on the first visit, and may be found hot now: little beside what was
    // learned then, which is there. (How soon the modules came decides nothing of it.)
    const asked = site.modules;
    const second = await openShell(browser, url, 'aot: second visit', context);
    if (!second) return;
    state = await taken(second.page);
    if (asked >= state.shipped && site.modules === asked) ok('aot: second visit asked the server for no module');
    else failed('aot: second visit asked the server for modules', `${site.modules - asked} of ${state.shipped}, the first ${asked}`);
    if (state.modules.fetched === state.shipped && state.modules.fromStore > 0 && state.made.loaded > 0 && !state.modules.failed)
      ok(`aot: second visit took ${state.made.loaded} images made here from the store, ${state.modules.fromStore} modules, ` +
        `and the ${state.shipped} shipped ones (prompt after ${second.ms} ms; the first: ${first.ms} ms)`);
    else failed('aot: second visit from the store', JSON.stringify(state));
    const before = state.counts;
    const secondMs = await workload(second.page, 'aot: second visit');
    state = await settle(second.page);
    const added = state.counts.recorded;
    if (added <= learned / 4 && !state.made.failed) ok(`aot: second visit learned ${added} blocks more than the first's ${learned}`);
    else failed('aot: second visit translated again', JSON.stringify({made: state.made, recorded: added, learned}));
    const ran = since(state.counts, before);
    if (share(ran) >= 0.999)
      ok(`aot: second visit ahead of time: ${percent(share(ran))} of ${ran.aot + ran.interpreted} blocks`);
    else failed('aot: second visit ahead of time', JSON.stringify({before, after: state.counts}));
    await second.page.close();

    // The third: there is nothing left to learn of the same commands.
    const third = await openShell(browser, url, 'aot: third visit', context);
    if (!third) return;
    await taken(third.page);
    await workload(third.page, 'aot: third visit');
    state = await settle(third.page);
    // A region's new blocks go to the translator four at a time (worker.mjs, translateMore), so fewer
    // may be left of each region the visits before ran, and the interpreter runs them again.
    const left = state.counts.recorded, regions = state.modules.fetched + state.modules.fromStore;
    if (state.made.built === 0 && left < 4 * regions) ok(`aot: third visit translated nothing again (${left} blocks short of a batch)`);
    else failed('aot: third visit translated again', JSON.stringify({made: state.made, recorded: left, regions}));
    await third.page.close();

    // Every block in the interpreter, to compare.
    const interpreted = await openShell(browser, `${url}?aot=off`, 'aot: interpreter only', context);
    if (!interpreted) return;
    const interpretedMs = await workload(interpreted.page, 'aot: interpreter only');
    state = await aotState(interpreted.page);
    if (state.counts.aot === 0) ok('aot: ?aot=off ran nothing ahead of time');
    else failed('aot: ?aot=off', JSON.stringify(state.counts));
    // ?aot=train takes no image and gives what ran: code of the root's files by their name, any other region
    // with its bytes (tools/aot_page_image.sh; tests/wasm/aot_large_mapping.mjs makes an image of such ones).
    const recording = await openShell(browser, `${url}?aot=train`, 'aot: training', context);
    if (!recording) return;
    const training = await recording.page.evaluate(async () => {
      const {profile, regions} = await globalThis.vmiaAotTraining();
      const hex = async bytes => [...new Uint8Array(await crypto.subtle.digest('SHA-256', bytes))]
        .map(b => b.toString(16).padStart(2, '0')).join('');
      const right = await Promise.all([...regions].map(async ([digest, bytes]) => digest === await hex(bytes.slice())));
      return {lines: profile.split('\n').length, regions: regions.size, right: right.every(Boolean),
              shipped: globalThis.vmiaAot?.shipped ?? 0};
    });
    if (training.lines > 100 && training.right && !training.shipped)
      ok(`aot: ?aot=train gave ${training.lines} lines and ${training.regions} regions' bytes`);
    else failed('aot: ?aot=train', JSON.stringify(training));
    note(`aot: workload ${firstMs} ms on the first visit, ${secondMs} ms on the second, ` +
      `${interpretedMs} ms interpreted (${(interpretedMs / secondMs).toFixed(1)}x)`);
  } finally {
    await context.close();
    site.close();
    rmSync(profile, {recursive: true, force: true, maxRetries: 5});
  }
}

// One pixel of the page as a person sees it: [r, g, b].
async function pixel(page, x, y) {
  const png = await page.screenshot({clip: {x, y, width: 1, height: 1}});
  const chunks = [];
  for (let at = 8; at < png.length;) {
    const length = png.readUInt32BE(at), type = png.toString('latin1', at + 4, at + 8);
    if (type === 'IDAT') chunks.push(png.subarray(at + 8, at + 8 + length));
    at += 12 + length;
  }
  // One pixel has no neighbours: whatever its row's filter, its bytes are the raw ones.
  const row = inflateSync(Buffer.concat(chunks));
  return [row[1], row[2], row[3]];
}
const near = (got, want) => got.every((value, i) => Math.abs(value - want[i]) <= 8);

// wl_window's colours (tests/web/wl_window.c), its size, and where the page puts a first window.
const BLUE = [0x20, 0x60, 0xc0], GREEN = [0x20, 0xc0, 0x60];
const WINDOW = {x: 48, y: 48, width: 240, height: 160};

// What a person types with an input method, copies, pastes and does with a pointer the program holds, through the
// page (input.mjs; tests/web/input.mjs tries that alone) and the guest's compositor to `wl_window input`.
async function desktopInput(browser, url, engine) {
  const name = 'desktop input';
  const context = await browser.newContext({viewport: {width: 900, height: 640}, deviceScaleFactor: 1});
  if (engine === 'chromium') await context.grantPermissions(['clipboard-write']);
  const page = await context.newPage();
  const expect = async (what, line) => {
    await waitFor(page, text => text.includes(`wl_window: ${line}`), 30000, `wl_window: ${line}`);
    ok(`${name}: ${what}`);
  };
  const focused = id => waitForPage(page, id => document.activeElement.id === id, id, {timeout: 30000});
  // A field of the page's own, for the browser's own copy and paste.
  const field = async text => {
    await page.evaluate(text => {
      const field = Object.assign(document.createElement('textarea'), {id: 'clip', value: text});
      field.style.cssText = 'position:fixed;right:0;bottom:0;width:80px;height:30px;z-index:99';
      document.body.append(field);
      field.focus(), field.select();
    }, text);
  };
  const back = async () => {
    await page.evaluate(() => document.getElementById('clip').remove());
    await page.evaluate(() => document.getElementById('screen').focus());
  };
  try {
    await page.goto(`${url}?gui=/usr/local/bin/wl_window%20input&screen=2d`);
    await expect('shown', 'shown');
    const box = await page.locator('#screen').boundingBox();
    const x = box.x + WINDOW.x + WINDOW.width / 2, y = box.y + WINDOW.y + WINDOW.height / 2;
    await page.mouse.click(x, y);
    await focused('screenText'); // the program takes text, and said where
    const caret = await page.locator('#screenText').evaluate(field => [field.offsetLeft, field.offsetTop]);
    if (caret[0] === WINDOW.x + 20 && caret[1] === WINDOW.y + 30) ok(`${name}: the text field where the caret is`);
    else failed(`${name}: the text field where the caret is`, `at ${caret}`);
    await page.keyboard.press('a');
    await expect('a key is a key', 'key 30');
    if (engine === 'chromium') {
      const devtools = await context.newCDPSession(page);
      await devtools.send('Input.imeSetComposition', {text: 'ni hao', selectionStart: 6, selectionEnd: 6});
      await expect('composing', 'preedit ni hao');
      await devtools.send('Input.insertText', {text: '你好，冒险岛'});
    } else {
      await page.keyboard.insertText('你好，冒险岛');
    }
    await expect('text', 'text 你好，冒险岛');
    const long = '长'.repeat(3000); // 9000 bytes: more than one message of the protocol holds
    await page.keyboard.insertText(long);
    await expect('a long text, whole', `text ${'长'.repeat(20)}; ${(long.length + 6) * 3} in all`);
    if ((await screen(page)).includes('cut in a character')) failed(`${name}: a long text`, 'cut in a character');

    const big = '贴'.repeat(100000);
    await field(big);
    await page.keyboard.press('Control+C');
    await back();
    await page.keyboard.press('Control+V');
    await expect('pasted from outside', `pasted ${big.length * 3} bytes: 贴`);
    await page.keyboard.press('Control+C');
    await expect('copied in the program', 'key 46');
    await page.waitForTimeout(1000);
    await page.keyboard.press('a'); // for a browser that writes the clipboard in a key's turn only
    await page.waitForTimeout(300);
    await field('');
    await page.keyboard.press('Control+V');
    const pasted = await page.inputValue('#clip');
    if (pasted === '从窗口里复制') ok(`${name}: pasted outside`);
    else failed(`${name}: pasted outside`, JSON.stringify(pasted));
    await back();

    await page.keyboard.press('l');
    await page.waitForTimeout(300);
    await page.mouse.click(x, y);
    await page.waitForTimeout(1000);
    if (await page.evaluate(() => document.pointerLockElement === null)) {
      note(`${name}: pointer lock: this browser gives none here: not tried`);
      if ((await screen(page)).includes('wl_window: locked')) failed(`${name}: pointer lock`, 'the program was told that it has the pointer');
    } else {
      await expect('pointer lock', 'locked');
      const motions = async () => ((await screen(page)).match(/wl_window: motion/g) ?? []).length;
      const before = await motions();
      await page.mouse.move(x + 30, y + 10);
      await expect('locked: how far the mouse went', 'relative ');
      if (await motions() === before) ok(`${name}: locked: and no place`);
      else failed(`${name}: locked: and no place`, 'a motion came');
      await page.evaluate(() => document.exitPointerLock()); // as Esc does
      await expect('the person takes the pointer back', 'unlocked');
    }
  } catch (error) {
    failed(name, `${error.message}\n${(await screen(page).catch(() => '')).slice(-1500)}`);
  } finally {
    await context.close();
  }
}

async function desktop(browser, url, kind) {
  const context = await browser.newContext({viewport: {width: 900, height: 640}, deviceScaleFactor: 1});
  const page = await context.newPage();
  await watchPolicy(page);
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  const name = `desktop ${kind}`;
  try {
    await page.goto(`${url}?gui=/usr/local/bin/wl_window&screen=${kind}`);
    await waitForPage(page, () => globalThis.vmiaDrawnWith, null, {timeout: 120000});
    const drawn = await page.evaluate(() => globalThis.vmiaDrawnWith);
    if (drawn !== kind) {
      note(`${name}: this browser has none: the page drew with ${drawn} instead`);
      return;
    }
    await waitFor(page, text => text.includes('wl_window: shown'), 120000, 'wl_window: shown');
    const box = await page.locator('#screen').boundingBox();
    const x = box.x + WINDOW.x + WINDOW.width / 2, y = box.y + WINDOW.y + WINDOW.height / 2;
    const colour = async (want, what) => {
      let got;
      for (const until = Date.now() + 10000; Date.now() < until; await page.waitForTimeout(100)) {
        got = await pixel(page, x, y);
        if (near(got, want)) return ok(`${name}: ${what}`);
      }
      await page.screenshot({path: join(out, `${prefix()}${name.replaceAll(' ', '-')}-failed.png`)}); // as it is now: a later step draws again
      failed(`${name}: ${what}`, `the window's middle is ${got}, want ${want}`);
    };
    await colour(BLUE, 'window drawn');
    await page.mouse.click(x, y);
    await waitFor(page, text => text.includes('wl_window: button 272'), 30000, 'wl_window: button 272');
    await colour(GREEN, 'click');
    await page.keyboard.press('a');
    await waitFor(page, text => text.includes('wl_window: key 30'), 30000, 'wl_window: key 30');
    ok(`${name}: key`);
    // A key held down: the browser repeats its press, which the guest is told of once; and it is let
    // go of when the keyboard leaves the desktop, whose keyup goes elsewhere.
    for (let press = 0; press < 4; ++press) await page.keyboard.down('b');
    await page.evaluate(() => document.getElementById('screen').blur());
    await waitFor(page, text => text.includes('wl_window: released 48'), 30000, 'wl_window: released 48');
    const presses = (await screen(page)).match(/wl_window: key 48/g)?.length;
    if (presses === 1) ok(`${name}: a held key`);
    else failed(`${name}: a held key`, `pressed ${presses} times`);
    await page.keyboard.up('b');
    await page.evaluate(() => document.getElementById('screen').focus());
    await page.screenshot({path: join(out, `${prefix()}desktop-${kind}.png`)});
    await page.keyboard.press('Escape');
    await waitFor(page, text => text.includes('wl_window: done'), 30000, 'wl_window: done');
    ok(`${name}: Escape ends it`);
  } catch (error) {
    failed(name, `${error.message}\n${errors.join('\n')}`);
  } finally {
    await context.close();
  }
}

// A site that is one program's own (site.json's `app`, refactor/40-display.md section 4.1): the cover,
// then wl_window's 240x160 as large as 900x640 has room for (900x600, 20 below the top), where a click
// in either corner is the window's and one beside it is nobody's; the menu, whose Escape is not the
// program's; and what the page says once the program ends.
const APP = {name: 'A window', lang: 'en', keys: [{keys: ['A'], does: 'prints'}], starts: [
  {id: 'none', name: 'Nothing', query: 'gui=/bin/true'},
  {id: 'window', name: 'The window', note: 'Click it.', query: 'gui=/usr/local/bin/wl_window'}]};
async function oneProgram(browser, url, kind) {
  const context = await browser.newContext({viewport: {width: 900, height: 640}, deviceScaleFactor: 1});
  const page = await context.newPage();
  await watchPolicy(page);
  const name = `app ${kind}`;
  try {
    await page.goto(`${url}?start=window&screen=${kind}`);
    await page.waitForSelector('#cover .play', {timeout: 30000});
    const cover = await page.evaluate(() => [document.title, document.querySelector('.ways [aria-current]').textContent,
      document.querySelector('#cover .about').textContent, getComputedStyle(document.getElementById('bar')).display].join('|'));
    if (cover === 'A window|The window|Click it.|none') ok(`${name}: cover`);
    else failed(`${name}: cover`, cover);
    await page.click('#appWindow');
    await waitForPage(page, () => document.getElementById('cover').hidden, null, {timeout: 120000});
    const colour = async (points, what) => {
      let got;
      for (const until = Date.now() + 10000; Date.now() < until; await page.waitForTimeout(100)) {
        got = [];
        for (const [x, y, want] of points) got.push([await pixel(page, x, y), want]);
        if (got.every(([is, want]) => near(is, want))) return ok(`${name}: ${what}`);
      }
      failed(`${name}: ${what}`, JSON.stringify(got));
    };
    const corners = want => [[2, 23, want], [897, 617, want], [2, 10, [0, 0, 0]], [2, 630, [0, 0, 0]]];
    await colour(corners(BLUE), 'the window fills the page');
    await page.mouse.click(2, 630); // below the window
    await page.mouse.click(2, 23); // each press on it changes its colour
    await colour(corners(GREEN), 'a click in one corner');
    await page.mouse.click(897, 617);
    await colour(corners(BLUE), 'and in the other');
    const clicks = (await screen(page)).match(/wl_window: button 272/g)?.length;
    if (clicks === 2) ok(`${name}: clicks`);
    else failed(`${name}: clicks`, `${clicks} buttons`);
    await page.mouse.move(450, 20);
    await page.click('#appMenuButton');
    await page.locator('#appVolume').fill('30');
    const menu = await page.evaluate(() => [!document.getElementById('appMenu').hidden, localStorage.getItem('vmia.volume')].join());
    await page.keyboard.press('Escape');
    const after = await page.evaluate(() => [document.getElementById('appMenu').hidden, document.activeElement.id].join());
    if (menu === 'true,0.3' && after === 'true,screen') ok(`${name}: menu`);
    else failed(`${name}: menu`, `${menu}; ${after}`);
    await page.mouse.move(450, 20);
    await page.click('#appMenuButton');
    await page.selectOption('#appType', 'on');
    const chosen = await page.evaluate(() => [document.getElementById('appMenu').hidden, document.activeElement.id, localStorage.getItem('vmia.inputMethod')].join());
    if (chosen === 'true,screen,"on"') ok(`${name}: the input method switch`); // this program takes no text
    else failed(`${name}: the input method switch`, chosen);
    await page.screenshot({path: join(out, `${prefix()}app-${kind}.png`)});
    await page.keyboard.press('a');
    await waitFor(page, text => text.includes('wl_window: key 30'), 30000, 'wl_window: key 30');
    await page.keyboard.press('Escape');
    await waitForPage(page, () => document.querySelector('#cover.stopped h1')?.textContent === 'The program has ended', null, {timeout: 30000});
    ok(`${name}: the end`);
  } catch (error) {
    failed(name, error.message);
  } finally {
    await context.close();
  }
}

// The instance's screen (?gui-settings=screen=WxH,wayland=off, refactor/40-display.md section 8):
// tests/android/screen.c (/usr/local/bin/android-screen in SITE_DIR's root file system) paints
// /dev/fb0 red and blue, the page shows it in the screen's window (where a first window goes), and a
// click there is a finger on /dev/input/event0 ("screen ok"); then, where the browser takes touches
// (chromium's DevTools protocol), two fingers of the page's touchscreen are two slots, the second
// staying in its slot when the first is lifted ("fingers ok").
const RED = [0xff, 0, 0], FB_BLUE = [0, 0, 0xff];
const SCREEN = {width: 64, height: 48};
async function instanceScreen(browser, url) {
  const context = await browser.newContext({viewport: {width: 900, height: 640}, deviceScaleFactor: 1, hasTouch: true});
  const settings = `&gui-settings=${encodeURIComponent(`screen=${SCREEN.width}x${SCREEN.height},wayland=off`)}`;
  const open = async (args, name) => {
    const page = await context.newPage();
    await watchPolicy(page);
    await page.goto(`${url}?gui=${encodeURIComponent(`/usr/local/bin/android-screen ${args}`)}${settings}`);
    const box = await page.locator('#screen').boundingBox();
    // A whole pixel of the page: Firefox and WebKit cut a click's coordinates to one.
    const at = (x, y) => ({x: Math.ceil(box.x) + WINDOW.x + x, y: Math.ceil(box.y) + WINDOW.y + y});
    let left, right;
    for (const until = Date.now() + 120000; Date.now() < until; await page.waitForTimeout(200)) {
      const message = await workerFailed(page);
      if (message) throw failFast(message);
      const a = at(8, 24), b = at(SCREEN.width - 8, 24);
      left = await pixel(page, a.x, a.y), right = await pixel(page, b.x, b.y);
      if (near(left, RED) && near(right, FB_BLUE)) {
        ok(`${name}: the framebuffer's red and blue on the page`);
        return {page, at};
      }
    }
    throw new Error(`the screen's window shows ${left} and ${right}, want ${RED} and ${FB_BLUE}; the terminal:\n${await screen(page)}`);
  };
  try {
    const mouse = await open(`screen ${SCREEN.width} ${SCREEN.height} 10 20`, 'screen');
    const click = mouse.at(10, 20);
    await mouse.page.mouse.click(click.x, click.y);
    await waitFor(mouse.page, text => /screen ok|FAIL/.test(text), 30000, 'screen ok');
    const said = await screen(mouse.page);
    if (/screen ok/.test(said)) ok('screen: the mouse is a finger on the touchscreen');
    else failed('screen: the mouse is a finger on the touchscreen', said);
    await mouse.page.screenshot({path: join(out, `${prefix()}screen.png`)});
    await mouse.page.close();
    if (engine !== 'chromium') return note('screen: fingers: not tried (touches are sent by chromium\'s DevTools protocol)');

    const touch = await open(`fingers ${SCREEN.width} ${SCREEN.height} 10 20 40 30`, 'screen fingers');
    const cdp = await context.newCDPSession(touch.page);
    const a = {...touch.at(10, 20), id: 1}, b = {...touch.at(40, 30), id: 2};
    const send = async (type, touchPoints) => {
      await cdp.send('Input.dispatchTouchEvent', {type, touchPoints});
      await touch.page.waitForTimeout(150);
    };
    await send('touchStart', [a]);
    await send('touchStart', [a, b]);
    // touchEnd names the points that end: a lifted while b stays, then b.
    await send('touchEnd', [a]);
    await send('touchEnd', [b]);
    await waitFor(touch.page, text => /fingers ok|FAIL/.test(text), 30000, 'fingers ok');
    const fingers = await screen(touch.page);
    if (/fingers ok/.test(fingers)) ok('screen: two fingers of the page are two slots of the touchscreen');
    else failed('screen: two fingers of the page are two slots of the touchscreen', fingers);
  } catch (error) {
    failed('screen', error.message);
  } finally {
    await context.close();
  }
}

// The screen lost while the window shows: drawn again the next way, input still reaching the window.
const NEXT = {webgpu: 'webgl2', webgl2: '2d'};
async function screenLost(browser, url, kind) {
  const context = await browser.newContext({viewport: {width: 900, height: 640}, deviceScaleFactor: 1});
  const page = await context.newPage();
  await watchPolicy(page);
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  const name = `desktop ${kind} lost`;
  try {
    await page.goto(`${url}?gui=/usr/local/bin/wl_window&screen=${kind}`);
    await waitForPage(page, () => globalThis.vmiaDrawnWith, null, {timeout: 120000});
    if (await page.evaluate(() => globalThis.vmiaDrawnWith) !== kind) {
      note(`${name}: this browser has no ${kind}: not tried`);
      return;
    }
    await waitFor(page, text => text.includes('wl_window: shown'), 120000, 'wl_window: shown');
    const box = await page.locator('#screen').boundingBox();
    const x = box.x + WINDOW.x + WINDOW.width / 2, y = box.y + WINDOW.y + WINDOW.height / 2;
    const colour = async (want, what) => {
      let got;
      for (const until = Date.now() + 10000; Date.now() < until; await page.waitForTimeout(100)) {
        got = await pixel(page, x, y);
        if (near(got, want)) return ok(`${name}: ${what}`);
      }
      await page.screenshot({path: join(out, `${prefix()}${name.replaceAll(' ', '-')}-failed.png`)}); // as it is now: a later step draws again
      failed(`${name}: ${what}`, `the window's middle is ${got}, want ${want}`);
    };
    await colour(BLUE, 'window drawn');
    // What draws now: the browser may have lost the first one by itself.
    const before = await page.evaluate(() => globalThis.vmiaDrawnWith);
    const want = NEXT[before];
    if (!want) return failed(name, `drawn with ${before} before the loss, which cannot be lost`);
    await page.evaluate(() => globalThis.vmiaLoseScreen());
    await waitForPage(page, want => globalThis.vmiaDrawnWith === want, want, {timeout: 30000});
    ok(`${name}: now drawn with ${want} (${await page.textContent('#status')})`);
    await colour(BLUE, `window drawn again with ${want}`);
    await page.mouse.click(x, y);
    await waitFor(page, text => text.includes('wl_window: button 272'), 30000, 'wl_window: button 272');
    await colour(GREEN, 'click');
    await page.keyboard.press('a');
    await waitFor(page, text => text.includes('wl_window: key 30'), 30000, 'wl_window: key 30');
    ok(`${name}: key`);
    await page.screenshot({path: join(out, `${prefix()}desktop-${kind}-lost.png`)});
    await page.keyboard.press('Escape');
    await waitFor(page, text => text.includes('wl_window: done'), 30000, 'wl_window: done');
    ok(`${name}: Escape ends it`);
  } catch (error) {
    failed(name, `${error.message}\n${errors.join('\n')}`);
  } finally {
    await context.close();
  }
}

const prefix = () => (engine === 'chromium' ? '' : `${engine}-`);

// ---- Push Back (refactor/11-snapshot.md) ----------------------------------------------------------

// Clicks Push Back and waits for what the page says: {pushed} (globalThis.vmiaLastPushed) or {error}.
async function pushBack(page) {
  await page.evaluate(() => { globalThis.vmiaLastPushed = undefined; });
  await page.click('#pushBackBtn');
  for (const until = Date.now() + 120000; Date.now() < until;) {
    const pushed = await page.evaluate(() => globalThis.vmiaLastPushed);
    if (pushed) return {pushed};
    const status = await page.textContent('#status');
    if (/no snapshot|failed/.test(status)) return {error: status};
    await page.waitForTimeout(200);
  }
  return {error: `nothing in 120 s: ${await page.textContent('#status')}`};
}

// The native vmia restores `file` with what it is given (`args`, before the file), the shell's
// lines on its standard input; with no --root, a VMIA_HOME of its own (`home`).
function nativeRestore(file, args, input, home) {
  return spawnSync(nativeVmia, ['restore', ...args, file], {
    input, encoding: 'utf8', timeout: 120000, env: {...process.env, ...(home ? {VMIA_HOME: home} : {})},
  });
}

// How a native restore ended, for a failure's message: its status, or the signal that killed it
// (status null), and spawnSync's own error (its timeout, ETIMEDOUT) when there is one.
const exited = r => `status ${r.status}` + (r.signal ? `, signal ${r.signal}` : '') +
  (r.error ? `, error ${r.error.code ?? r.error.message}` : '');

async function pushBackAndRestore(page, name) {
  try {
    await run(page, 'V=pushed-$((6 * 7)); umask 027');
    const {pushed, error} = await pushBack(page);
    if (!pushed) return failed(`${name}: snapshot`, error);
    ok(`${name}: snapshot of the shell (${(pushed.size / 1024).toFixed(0)} KiB)`);
    await expectOutput(page, `${name}: the page's shell goes on`, 'echo "$V $PWD $(umask)"', 'pushed-42 /root 0027');
    if (!nativeVmia) return note(`${name}: native restore: no native vmia given: not tried`);
    const restored = nativeRestore(pushed.path, ['--root', join(site, 'rootfs.pack')],
                                   'echo "restored: $V $PWD $(umask) $(tty)"\nexit 3\n');
    const line = restored.stdout?.split(/\r?\n/).find(l => l.startsWith('restored: '));
    if (restored.status === 3 && line === 'restored: pushed-42 /root 0027 /dev/pts/0')
      ok(`${name}: vmia restore goes on natively (${line})`);
    else failed(`${name}: vmia restore`, `${exited(restored)}, stdout ${JSON.stringify(restored.stdout)}, ` +
                `stderr ${JSON.stringify(restored.stderr)}`);
  } catch (error) {
    failed(name, error.message);
  }
}

// ---- Save and Load (refactor/39-terminals.md section 6.5) -----------------------------------------

// Clicks Save (or Save & stop) and waits for the download: {file, size, ms} or {error}, the status
// the page shows when it refused.
async function save(page, stop, file) {
  await page.evaluate(() => { globalThis.vmiaLastSaved = undefined; });
  const download = page.waitForEvent('download', {timeout: 120000}).catch(error => ({error}));
  const began = Date.now();
  await page.click(stop ? '#saveStopBtn' : '#saveBtn');
  for (const until = Date.now() + 120000; Date.now() < until;) {
    const saved = await page.evaluate(() => globalThis.vmiaLastSaved);
    if (saved) {
      const got = await download;
      if (got.error) return {error: `no download: ${got.error.message}`};
      if (got.suggestedFilename() !== 'session.vmia-snap') return {error: `downloaded as ${got.suggestedFilename()}`};
      await got.saveAs(file);
      return {file, size: saved.size, ms: saved.ms, wall: Date.now() - began, status: await page.textContent('#status')};
    }
    const status = await page.textContent('#status');
    if (/no snapshot|failed/.test(status)) return {error: status};
    await page.waitForTimeout(100);
  }
  return {error: `nothing in 120 s: ${await page.textContent('#status')}`};
}

// Loads `file` with the page's Load (the file input), accepting the question it asks first.
async function load(page, file) {
  await page.evaluate(() => { globalThis.vmiaLoaded = undefined; });
  const began = Date.now();
  await page.setInputFiles('#loadFile', file);
  await waitForPage(page, () => globalThis.vmiaLoaded, null, {timeout: 120000});
  return {...(await page.evaluate(() => globalThis.vmiaLoaded)), ms: Date.now() - began};
}

// The counter's ticks in `text`, and whether it said DONE: each tick should appear once.
const ticks = text => (text.match(/^tick \d+$/gm) ?? []).map(line => Number(line.slice(5)));
const counted = (before, after) => {
  const all = [...before, ...after];
  const want = Array.from({length: 12}, (_, i) => i + 1);
  return before.length > 0 && after.length > 0 && all.length === 12 && all.every((n, i) => n === want[i]);
};

// The case's mode, for its lines: isolated or not.
async function saveAndLoad(page, name, home) {
  const work = join(out, 'save', `${engine}-${name.replace(/\W+/g, '-')}`);
  rmSync(work, {recursive: true, force: true});
  mkdirSync(work, {recursive: true});
  try {
    // A file of the GPU's drivers held open: not saved, and the page says why, as core says it.
    if ((await run(page, '[ -e /usr/lib/vmia/libEGL.so.1 ] && echo gpu')) === 'gpu') {
      await run(page, 'exec 3</usr/lib/vmia/libEGL.so.1');
      const refused = await save(page, false, join(work, 'refused.vmia-snap'));
      if (refused.error && /no snapshot: descriptor 3 is a file of \/usr\/lib\/vmia/.test(refused.error))
        ok(`${name}: refused with core's reason (${refused.error})`);
      else failed(`${name}: refusal`, JSON.stringify(refused));
      await run(page, 'exec 3<&-');
    } else {
      note(`${name}: the page has no GPU here: the drivers' refusal not tried`);
    }
    // Save: the shell goes on here, and natively from the file with no --root.
    await run(page, 'V=saved-$((6 * 7)); umask 027');
    const shell = join(work, 'session.vmia-snap');
    const saved = await save(page, false, shell);
    if (saved.error) return failed(`${name}: save`, saved.error);
    ok(`${name}: saved session.vmia-snap (${(saved.size / 1048576).toFixed(2)} MiB in ${saved.ms.toFixed(0)} ms; ` +
       `${saved.wall} ms from the click to the file)`);
    await expectOutput(page, `${name}: the page's shell goes on`, 'echo "$V $PWD $(umask)"', 'saved-42 /root 0027');
    if (nativeVmia) {
      rmSync(home, {recursive: true, force: true});
      const began = Date.now();
      const restored = nativeRestore(shell, [], 'echo "restored: $V $PWD $(umask) $(tty)"\nexit 3\n', home);
      const line = restored.stdout?.split(/\r?\n/).find(l => l.startsWith('restored: '));
      if (restored.status === 3 && line === 'restored: saved-42 /root 0027 /dev/pts/0' &&
          /fetching the snapshot's root file system from http:\/\/127\.0\.0\.1:\d+\/rootfs-[0-9a-f]{64}\.pack/.test(restored.stderr))
        ok(`${name}: vmia restore without --root fetched the page's content-addressed pack and goes on (${Date.now() - began} ms)`);
      else failed(`${name}: vmia restore without --root`, `${exited(restored)}, stdout ` +
                  `${JSON.stringify(restored.stdout)}, stderr ${JSON.stringify(restored.stderr)}`);
    } else {
      note(`${name}: native restore: no native vmia given: not tried`);
    }

    await shareCase(page, name, home);

    // Load: not a snapshot; then the saved file back in the page, in place of the running shell.
    const junk = join(work, 'notes.txt');
    writeFileSync(junk, 'not a snapshot\n');
    const wrong = await load(page, junk);
    if (wrong.error && /not a vmia snapshot/.test(wrong.error) && (await screen(page)).includes('not a vmia snapshot'))
      ok(`${name}: load of a file that is no snapshot says so (${wrong.error})`);
    else failed(`${name}: load of a file that is no snapshot`, JSON.stringify(wrong));
    const back = await load(page, shell);
    if (back.error) failed(`${name}: load of session.vmia-snap`, back.error);
    else {
      ok(`${name}: loaded session.vmia-snap (${back.ms} ms: ${back.text})`);
      await expectOutput(page, `${name}: the loaded shell goes on`, 'echo "$V $PWD $(umask) $(tty)"', 'saved-42 /root 0027 /dev/pts/0');
    }

    // The counter, saved with Save & stop at its second tick here, goes on natively: none missing,
    // none repeated.
    await page.keyboard.type('exec /usr/local/bin/counter');
    await page.keyboard.press('Enter');
    await waitFor(page, text => /^tick 2$/m.test(text), 60000, 'tick 2');
    const counter = join(work, 'counter.vmia-snap');
    const stopped = await save(page, true, counter);
    if (stopped.error) failed(`${name}: save & stop of the counter`, stopped.error);
    else {
      await page.waitForTimeout(500);
      const shown = await screen(page);
      const here = ticks(shown.split('\n').slice(shown.split('\n').findLastIndex(l => l.includes('exec /usr/local/bin/counter'))).join('\n'));
      if (!(await page.evaluate(() => document.getElementById('saveBtn').disabled)) || !/stopped/.test(stopped.status))
        failed(`${name}: save & stop`, `the page still runs it: ${stopped.status}`);
      if (nativeVmia) {
        const restored = nativeRestore(counter, [], '', home);
        const there = ticks(restored.stdout ?? '');
        if (restored.status === 0 && /^DONE$/m.test(restored.stdout) && counted(here, there))
          ok(`${name}: the counter saved here at tick ${here.at(-1)} goes on natively from tick ${there[0]} to DONE`);
        else failed(`${name}: the counter natively`, `page ${JSON.stringify(here)}, native ${JSON.stringify(there)}, ` +
                    `${exited(restored)}, stderr ${JSON.stringify(restored.stderr)}`);
      }
    }

    // A snapshot the native vmia took of the counter (pipes, no terminal) at its second tick, and one
    // with the host's default CPU baseline (x86-64-v3-crypto on most machines, which the page's
    // interpreter executes: refactor/34-wasm.md section 5.4), loaded here (the page has stopped).
    if (nativeVmia) {
      for (const cpu of ['x86-64-v2', null]) {
        const file = join(work, `native-${cpu ?? 'default'}.vmia-snap`);
        const frozen = await freezeCounter(file, cpu, join(work, `native-home-${cpu ?? 'default'}`));
        if (frozen.error) {
          failed(`${name}: native snapshot (${cpu ?? 'default CPU'})`, frozen.error);
          continue;
        }
        const loaded = await load(page, file);
        const what = `${name}: load of a native snapshot (--cpu ${cpu ?? 'default'})`;
        if (loaded.error) {
          failed(what, loaded.error);
          continue;
        }
        try {
          const text = await waitFor(page, text => /^DONE$/m.test(text), 60000, 'DONE');
          const there = ticks(text); // Load starts on a clean terminal
          if (counted(frozen.ticks, there) && loaded.terminal === false)
            ok(`${what}: frozen at tick ${frozen.ticks.at(-1)}, goes on here from tick ${there[0]} to DONE (${loaded.ms} ms)`);
          else failed(what, `native ${JSON.stringify(frozen.ticks)}, page ${JSON.stringify(there)}, ${JSON.stringify(loaded)}`);
        } catch (error) {
          failed(what, error.message);
        }
      }
    }
  } catch (error) {
    failed(name, error.message);
  }
}

// Share link (refactor/39-terminals.md section 6.7), the shell holding V=saved-42: the upload to
// serve.mjs's /s (the Worker's own code), the shell goes on; the link opened in another context (another
// visitor) restores it there; `vmia restore URL` with no --root goes on natively, reading the snapshot
// with range requests; Delete now, and then the link says it no longer opens, on the terminal.
async function shareCase(page, name, home) {
  await page.evaluate(() => { globalThis.vmiaLastShared = undefined; });
  const began = Date.now();
  await page.click('#shareBtn');
  await waitForPage(page, () => globalThis.vmiaLastShared, null, {timeout: 120000});
  const shared = await page.evaluate(() => globalThis.vmiaLastShared);
  const origin = new URL(page.url()).origin;
  if (shared.error) return failed(`${name}: share link`, shared.error);
  const panel = await page.textContent('#share');
  if (shared.link === `${origin}/?restore=${encodeURIComponent(shared.url)}` && panel.includes(shared.url) &&
      panel.includes('install.sh | sh -s -- --restore') && panel.includes('-Restore'))
    ok(`${name}: share link (${(shared.size / 1048576).toFixed(2)} MiB, upload ${shared.uploadMs.toFixed(0)} ms, ` +
       `${Date.now() - began} ms from the click to the link)`);
  else failed(`${name}: share link`, `${JSON.stringify(shared)} ${JSON.stringify(panel)}`);
  await expectOutput(page, `${name}: the shell goes on after sharing`, 'echo "$V $PWD $(umask)"', 'saved-42 /root 0027');

  // Another visitor opens the link: the session is restored in that browser.
  const visitor = await page.context().browser().newContext({viewport: {width: 1000, height: 620}, deviceScaleFactor: 1});
  try {
    const other = await visitor.newPage();
    const opened = Date.now();
    await other.goto(shared.link);
    await waitForPage(other, () => globalThis.vmiaLoaded, null, {timeout: 120000});
    const loaded = await other.evaluate(() => globalThis.vmiaLoaded);
    if (loaded.error) failed(`${name}: the link opened`, loaded.error);
    else {
      ok(`${name}: the link opened in another context (${Date.now() - opened} ms: ${loaded.text})`);
      // Restored lazily, the shell is there before its memory, all of which comes behind its back: the page
      // sees how much of it there is (the cover of app.mjs counts it).
      if (await other.evaluate(() => globalThis.crossOriginIsolated)) {
        await other.goto(`${shared.link}&lazy=1`);
        await waitForPage(other, () => globalThis.vmiaComing?.size * globalThis.vmiaComing?.blockSize >= globalThis.vmiaComing?.sourceSize,
                          null, {timeout: 60000});
        ok(`${name}: restored lazily, the page sees all of the snapshot come`);
        await expectOutput(other, `${name}: the shell restored lazily goes on`, 'echo "$V $PWD $(umask)"', 'saved-42 /root 0027');
      }
    }
    await other.close();
  } catch (error) {
    failed(`${name}: the link opened`, error.message);
  }

  // Natively, from the URL, with no --root.
  if (nativeVmia) {
    rmSync(home, {recursive: true, force: true});
    const restored = nativeRestore(shared.url, [], 'echo "restored: $V $PWD $(umask) $(tty)"\nexit 3\n', home);
    const line = restored.stdout?.split(/\r?\n/).find(l => l.startsWith('restored: '));
    if (restored.status === 3 && line === 'restored: saved-42 /root 0027 /dev/pts/0')
      ok(`${name}: vmia restore of the shared URL without --root goes on natively`);
    else failed(`${name}: vmia restore of the shared URL`, `${exited(restored)}, stdout ` +
                `${JSON.stringify(restored.stdout)}, stderr ${JSON.stringify(restored.stderr)}`);
  }

  // Delete now: the URL is gone, and the link says so on the terminal.
  await page.click('#shareDelete');
  await waitForPage(page, () => globalThis.vmiaLastShared?.deleted, null, {timeout: 30000}).catch(() => {});
  const gone = await page.evaluate(url => fetch(url).then(r => r.status), shared.url);
  try {
    const other = await visitor.newPage();
    await other.goto(shared.link);
    await waitForPage(other, () => globalThis.vmiaLoaded, null, {timeout: 60000});
    const loaded = await other.evaluate(() => globalThis.vmiaLoaded);
    const shown = await screen(other);
    if (gone === 404 && loaded.error && /404/.test(loaded.error) && shown.includes('404'))
      ok(`${name}: deleted: the URL is 404 and the link says so (${loaded.error})`);
    else failed(`${name}: delete`, `GET ${gone}, ${JSON.stringify(loaded)}`);
  } catch (error) {
    failed(`${name}: delete`, error.message);
  }
  await visitor.close();
  await page.focus('.xterm-helper-textarea');
}

// The counter under the native vmia (no terminal), frozen with `vmia snapshot --exit` at its second
// tick into `file`: {ticks} it printed, or {error}.
async function freezeCounter(file, cpu, home) {
  rmSync(home, {recursive: true, force: true});
  mkdirSync(home, {recursive: true});
  const env = {...process.env, VMIA_HOME: home};
  const guest = spawn(nativeVmia, ['run', '--name', 'counter', ...(cpu ? ['--cpu', cpu] : []), '--root',
                                   join(site, 'rootfs.pack'), '/usr/local/bin/counter'], {env, stdio: ['ignore', 'pipe', 'pipe']});
  let stdout = '', stderr = '';
  guest.stdout.on('data', chunk => { stdout += chunk; });
  guest.stderr.on('data', chunk => { stderr += chunk; });
  const ended = new Promise(resolve => guest.on('exit', resolve));
  for (const until = Date.now() + 60000; !/^tick 2$/m.test(stdout) && Date.now() < until;)
    await new Promise(resolve => setTimeout(resolve, 20));
  const snapshot = spawnSync(nativeVmia, ['snapshot', '--exit', 'counter', file], {env, encoding: 'utf8', timeout: 60000});
  const status = await ended;
  if (snapshot.status || status || !existsSync(file))
    return {error: `snapshot ${snapshot.status} ${snapshot.stderr}, run ${status}, ${stdout} ${stderr}`};
  return {ticks: ticks(stdout)};
}

// ---- Linux programs dropped on the page (refactor/39-terminals.md section 6.6) --------------------

// The example buttons (x86-64), the Load picker with the AArch64 example, and a program linked against
// glibc (the host's own /bin/true, when it is one), which the page refuses and says why.
async function elfCases(page) {
  const ran = async (what, start, want) => {
    try {
      const before = prompts(await screen(page));
      await start();
      const text = await waitFor(page, text => prompts(text) > before && want.test(text), 60000, `${what}'s output`);
      ok(`${what}: ${text.split('\n').find(line => want.test(line))}`);
    } catch (error) {
      failed(what, error.message);
    }
  };
  await page.waitForSelector('#intro button.example', {timeout: 10000}).catch(() => {});
  const buttons = await page.$$eval('#intro button.example', list => list.map(b => b.dataset.file));
  if (!buttons.includes('hello-x86_64') || !buttons.includes('hello-aarch64'))
    return failed('examples', `the banner offers ${JSON.stringify(buttons)}`);
  await ran('example hello (x86-64)', () => page.click('#intro button.example[data-file="hello-x86_64"]'),
            /^Hello from a static x86_64 Linux program/m);
  await ran('dropped AArch64 ELF', () => page.setInputFiles('#loadFile', join(site, 'examples', 'hello-aarch64')),
            /^Hello from a static aarch64 Linux program/m);
  const glibc = '/bin/true';
  const interp = spawnSync('readelf', ['-l', glibc], {encoding: 'utf8'}).stdout ?? '';
  if (!/ld-linux/.test(interp)) return note('glibc ELF: the host has no glibc /bin/true: not tried');
  await page.evaluate(() => { globalThis.vmiaRan = undefined; });
  await page.setInputFiles('#loadFile', glibc);
  await waitForPage(page, () => globalThis.vmiaRan, null, {timeout: 10000}).catch(() => {});
  const refused = await page.evaluate(() => globalThis.vmiaRan);
  if (refused?.error && /linked against glibc .*musl/.test(refused.error) && (await screen(page)).includes('which has musl'))
    ok(`glibc ELF refused: ${refused.error}`);
  else failed('glibc ELF', JSON.stringify(refused));
  await page.keyboard.press('Enter'); // a fresh prompt below the message
  await page.waitForTimeout(300);
}

// WebGPU in headless Chromium: SwiftShader's Vulkan under ANGLE and Dawn. Without these Chromium
// may give an adapter whose canvas never presents (refactor/40-display.md, section 5).
const WEBGPU = ['--enable-unsafe-webgpu', '--enable-features=Vulkan', '--use-angle=vulkan',
                '--use-vulkan=swiftshader', '--use-webgpu-adapter=swiftshader'];

// The banner as the page shows it.
const bannerOf = page => page.evaluate(() => {
  const intro = document.getElementById('intro');
  return {shown: Boolean(intro && !intro.hidden && intro.offsetHeight), text: intro?.textContent ?? '',
          link: intro?.querySelector('a')?.href ?? ''};
});

// The shell's cases, in a page of `url` (isolated or not: `mode`).
async function shellCases(browser, url, mode) {
  const shell = await openShell(browser, url, mode);
  if (!shell) return;
  const {page} = shell;
  const isolated = await page.evaluate(() => self.crossOriginIsolated);
  if (isolated === (mode === 'isolated')) ok(`${mode}: crossOriginIsolated ${isolated}`);
  else failed(`${mode}: crossOriginIsolated`, `${isolated}`);
  await expectOutput(page, `${mode}: ls / | wc -l`, 'ls / | wc -l', '17');
  // Push Back is there with ?push= alone.
  const pushHidden = await page.evaluate(() => document.getElementById('pushBackBtn')?.hidden);
  if (pushHidden === !url.includes('push=')) ok(`${mode}: Push Back ${pushHidden ? 'hidden without' : 'shown with'} ?push=`);
  else failed(`${mode}: Push Back`, `hidden: ${pushHidden}`);
  if (mode === 'isolated') {
    // The banner: one line of what this is, and the project's repository, build_web.sh's default
    // (the ticketed page's site.json names another: below).
    const banner = await bannerOf(page);
    if (banner.shown && /^Linux in your browser tab\./.test(banner.text) && banner.link === 'https://github.com/beordle/vmia')
      ok('banner: one line, and the repository by default');
    else failed('banner', JSON.stringify(banner));
    // The hint names both installers, behind Run locally.
    const hint = await page.evaluate(() => {
      const element = document.getElementById('hint');
      const before = element.hidden;
      document.getElementById('localBtn').click();
      const shown = !element.hidden && element.offsetHeight > 0;
      document.getElementById('localBtn').click();
      return {before, shown, after: element.hidden, text: element.textContent};
    });
    if (hint.before && hint.shown && hint.after && /curl -fsSL \S+install\.sh \| sh/.test(hint.text) &&
        /irm \S+install\.ps1 \| iex/.test(hint.text))
      ok('hint: curl and PowerShell, behind Run locally');
    else failed('hint', JSON.stringify(hint));
    await expectOutput(page, 'printf %.3f', "printf '%.3f\\n' 3.14159", '3.142');
    await expectOutput(page, 'tty', 'tty', '/dev/pts/0');
    // ^C interrupts the foreground job and the prompt comes back at once.
    try {
      const before = prompts(await screen(page));
      await page.keyboard.type('sleep 10');
      await page.keyboard.press('Enter');
      await page.waitForTimeout(1000);
      const start = Date.now();
      await page.keyboard.press('Control+C');
      const text = await waitFor(page, text => prompts(text) > before, 5000, 'prompt after ^C');
      if (!text.includes('^C')) failed('^C', `no ^C echoed:\n${text}`);
      else ok(`^C (prompt after ${Date.now() - start} ms)`);
    } catch (error) {
      failed('^C', error.message);
    }
    // A paste, as a person makes one: the line copied (Control+C in a field of its own), then
    // Shift+Insert in the terminal. A trusted paste: Firefox empties the clipboardData of a
    // ClipboardEvent a script makes, so the test cannot make one there.
    try {
      const before = prompts(await screen(page));
      await page.evaluate(() => {
        const field = Object.assign(document.createElement('input'), {id: 'clip', value: 'echo pas""ted'});
        document.body.append(field);
      });
      await page.focus('#clip');
      await page.keyboard.press('ControlOrMeta+A');
      await page.keyboard.press('ControlOrMeta+C');
      await page.evaluate(() => document.getElementById('clip').remove());
      await page.focus('.xterm-helper-textarea');
      await page.keyboard.press('Shift+Insert');
      await page.waitForTimeout(300);
      await page.keyboard.press('Enter');
      const text = await waitFor(page, text => prompts(text) > before, 30000, 'prompt after the paste');
      const lines = text.split('\n');
      if (lines[lines.length - 2] === 'pasted') ok('paste');
      else failed('paste', `got ${JSON.stringify(lines.slice(-3))}`);
    } catch (error) {
      failed('paste', error.message);
    }
    // A smaller window: the guest's terminal follows it (TIOCSWINSZ, SIGWINCH).
    await page.setViewportSize({width: 640, height: 400});
    await page.waitForTimeout(500);
    const size = await page.evaluate(() => globalThis.vmiaSize());
    await expectOutput(page, 'resize', 'stty size', `${size.rows} ${size.cols}`);
    await page.setViewportSize({width: 1000, height: 620});
    await page.waitForTimeout(500);
    await run(page, 'uname -sm; cat /etc/alpine-release; ls /');
    await page.screenshot({path: join(out, `${prefix()}page.png`)});
    note(`screenshot ${join(out, `${prefix()}page.png`)}`);
    await elfCases(page);
    // Push Back, which a page has with ?push=URL only.
    if (url.includes('push=')) await pushBackAndRestore(page, 'push back');
  }
  await saveAndLoad(page, `${mode}: save`, join(out, 'save', `${engine}-${mode}-home`));
  await shell.context.close();
}

const servers = [];
let ticketRelay;
const engines = (process.env.ENGINES || 'chromium,firefox,webkit').split(',').filter(Boolean);
try {
  // Cross-origin isolated, as serve.mjs serves it by default; and without COOP and COEP.
  const isolated = await startServer([]);
  servers.push(isolated.child);
  const plain = await startServer(['--no-isolation']);
  servers.push(plain.child);
  // The site's own relay, admitted by tickets (refactor/40-wisp.md, section 7.2): a Node relay that
  // takes nothing but a ticket minted with its secret, and the page served with a site.json naming
  // it and /ticket (serve.mjs mints them as the Worker does).
  const secretFile = join(out, 'ticket-secret'), siteFile = join(out, 'site-ticketed.json');
  writeFileSync(secretFile, createHash('sha256').update(`check H ${Date.now()}`).digest('base64'));
  const relayLog = [];
  ticketRelay = await startRelay({port: 0, ticketSecret: readFileSync(secretFile, 'utf8'), allow: ['127.0.0.1'],
                                        map: {'web.test': '127.0.0.1'}, log: text => relayLog.push(text)});
  const repo = 'https://github.com/example/vmia';
  writeFileSync(siteFile, JSON.stringify({wisp: ticketRelay.url, ticket: '/ticket', repo}));
  const ticketed = await startServer(['--no-isolation', '--ticket-secret-file', secretFile, '--site-json', siteFile]);
  servers.push(ticketed.child);
  const appFile = join(out, 'site-app.json');
  writeFileSync(appFile, JSON.stringify({app: APP}));
  const app = await startServer(['--site-json', appFile]);
  servers.push(app.child);
  const served = (await fetch(plain.url)).headers.get('content-security-policy') ?? '';
  if (/'wasm-unsafe-eval'/.test(served) && /frame-ancestors/.test(served)) ok('the page comes with its content security policy');
  else failed('the page comes with its content security policy', JSON.stringify(served));
  for (engine of engines) {
    const type = playwright[engine];
    if (!type || !existsSync(type.executablePath())) {
      note(`skipped: ${engine} not installed`);
      continue;
    }
    const browser = await type.launch();
    note(`${browser.version()}`);
    try {
      await shellCases(browser, `${isolated.url}?push=/cos/from-web.snap`, 'isolated');
      await shellCases(browser, plain.url, 'not isolated');

      // ?wisp= and ?dns= (refactor/40-wisp.md): the shell's network goes through a Wisp relay (the
      // Node one, here) over the browser's WebSocket, to an HTTP server on this machine by a name only
      // the relay knows.
      const web = createHttp((request, response) => response.end(`hello from ${request.url}\n`));
      await new Promise(resolve => web.listen(0, '127.0.0.1', resolve));
      const relay = await startRelay({port: 0, token: 'page', allow: ['127.0.0.1'], map: {'web.test': '127.0.0.1'}});
      const query = `?wisp=${encodeURIComponent(`${relay.url}?token=page`)}&dns=${encodeURIComponent('localhost answer:127.0.0.1,::1; fake-ip')}`;
      const third = await openShell(browser, plain.url + query, 'wisp');
      if (third) {
        const before = (await taken(third.page)).counts;
        await expectOutput(third.page, 'wisp: wget through the relay', `wget -q -O- http://web.test:${web.address().port}/page`,
                           'hello from /page');
        // The network and the code made ahead of time together: the page's default.
        const state = await settle(third.page);
        const ran = since(state.counts, before);
        if (ran.aot > ran.interpreted && !state.made.failed)
          ok(`wisp: with code made ahead of time (${percent(share(ran))} of the blocks; ${state.made.built} images made here)`);
        else failed('wisp: with code made ahead of time', JSON.stringify(state));
        await third.context.close();
      }
      await relay.close();

      // The site's relay by default, with a ticket from /ticket; and the same relay named with
      // ?wisp= (no ticket, no token): refused, the guest has no network.
      const fakeIp = `?dns=${encodeURIComponent('localhost answer:127.0.0.1,::1; fake-ip')}`;
      const fourth = await openShell(browser, ticketed.url + fakeIp, 'wisp ticket');
      if (fourth) {
        await expectOutput(fourth.page, 'wisp: the site\'s relay with a ticket', `wget -q -O- http://web.test:${web.address().port}/ticketed`,
                           'hello from /ticketed');
        const banner = await bannerOf(fourth.page);
        if (banner.shown && banner.link === repo) ok(`banner: the site's repository (${banner.link})`);
        else failed('banner: the site\'s repository', JSON.stringify(banner));
        await fourth.context.close();
      }
      if (engine === 'chromium') {
        const refusedBefore = relayLog.filter(line => /refused/.test(line)).length;
        const fifth = await openShell(browser, `${plain.url}${fakeIp}&wisp=${encodeURIComponent(ticketRelay.url)}`, 'wisp no ticket');
        if (fifth) {
          const said = await run(fifth.page, `wget -q -O- http://web.test:${web.address().port}/nope 2>&1; echo "status $?"`);
          if (/status 1/.test(said) && relayLog.filter(line => /refused/.test(line)).length > refusedBefore)
            ok('wisp: the relay refuses a page without a ticket');
          else failed('wisp: the relay refuses a page without a ticket', JSON.stringify(said));
          await fifth.context.close();
        }
      }
      web.close();

      // The code made ahead of time, not isolated: nothing of it needs SharedArrayBuffer.
      if (workloadWant && engine === 'chromium') await promptFirst(browser, plain.url);
      if (workloadWant) await aheadOfTime(browser, type, plain.url);
      else note('aot: no VMIA_TEST_ROOTFS: not tried');
    } finally {
      await browser.close();
    }

    // The desktop with each renderer, and its fallback when one is lost.
    const gpu = await type.launch(engine === 'chromium' ? {args: WEBGPU} : {});
    try {
      for (const kind of ['webgpu', 'webgl2', '2d']) {
        await desktop(gpu, isolated.url, kind);
        await oneProgram(gpu, app.url, kind);
      }
      await desktopInput(gpu, isolated.url, engine);
      for (const kind of ['webgpu', 'webgl2']) await screenLost(gpu, isolated.url, kind);
      await instanceScreen(gpu, isolated.url);
    } finally {
      await gpu.close();
    }
    if (violations.length) failed('content security policy', violations.splice(0).slice(0, 5).join('\n'));
    else ok('content security policy: nothing refused');
  }
} catch (error) {
  failed('page', error.stack);
} finally {
  for (const child of servers) child.kill();
  await ticketRelay?.close();
}
process.exit(failures ? 1 : 0);
