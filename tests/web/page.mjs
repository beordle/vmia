// The browser page in headless Chromium (tests/web/run.sh): a login shell comes up in the page's
// terminal, and what a person types, pastes and resizes reaches it, with the answers the same
// commands give natively. Playwright drives the page; it is the machine's, not a dependency of
// vmia's (PLAYWRIGHT names its package directory).
//
//   node tests/web/page.mjs PLAYWRIGHT_DIR SITE_DIR OUT_DIR
//
// Exits 0 when every step passed, 1 when one failed; writes OUT_DIR/page.png.
import {spawn} from 'node:child_process';
import {createServer as createHttp} from 'node:http';
import {join} from 'node:path';
import {pathToFileURL, fileURLToPath} from 'node:url';

const [playwrightDir, site, out] = process.argv.slice(2);
const {chromium} = await import(pathToFileURL(join(playwrightDir, 'index.mjs')).href);
const serve = fileURLToPath(new URL('../../runtime/embed/web/serve.mjs', import.meta.url));
const {startServer: startRelay} = await import(new URL('../../runtime/embed/wisp/server.mjs', import.meta.url).href);

let failures = 0;
const ok = name => console.log(`web: ${name} ok`);
const failed = (name, why) => {
  console.log(`web: ${name}: ${why}`);
  ++failures;
};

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

// Alpine's /etc/profile: \h:\w\$ , in /root. A prompt with nothing typed after it yet, and any.
const PROMPT = /^\S+:~# ?$/m;
const PROMPT_LINE = /^\S+:~# ?/;
const screen = page => page.evaluate(() => globalThis.vmiaScreen?.() ?? '');
// How many prompts the screen shows, and whether the shell waits at the last one.
const prompts = text => {
  const lines = text.split('\n');
  return lines.filter(line => PROMPT_LINE.test(line)).length - (PROMPT.test(lines[lines.length - 1]) ? 0 : 0.5);
};

async function waitFor(page, test, timeout, what) {
  const until = Date.now() + timeout;
  for (;;) {
    const text = await screen(page);
    if (test(text)) return text;
    if (Date.now() > until) throw new Error(`no ${what} in ${timeout / 1000} s; the screen:\n${text}`);
    await page.waitForTimeout(100);
  }
}

// Types `command` and Enter, and waits for the next prompt: what the command printed.
async function run(page, command, timeout = 60000) {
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

async function openShell(browser, url, name) {
  const context = await browser.newContext({viewport: {width: 1000, height: 620}, deviceScaleFactor: 1});
  const page = await context.newPage();
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  await page.goto(url);
  try {
    await waitFor(page, text => Number.isInteger(prompts(text)) && prompts(text) > 0, 180000, 'prompt');
    ok(`${name}: prompt`);
  } catch (error) {
    failed(`${name}: prompt`, `${error.message}\n${errors.join('\n')}\nstatus: ${await page.textContent('#status')}`);
    await context.close();
    return null;
  }
  return {context, page};
}

const browser = await chromium.launch();
const servers = [];
try {
  // Cross-origin isolated, as serve.mjs serves it by default.
  const isolated = await startServer([]);
  servers.push(isolated.child);
  const shell = await openShell(browser, isolated.url, 'isolated');
  if (shell) {
    const {page} = shell;
    if (await page.evaluate(() => self.crossOriginIsolated)) ok('crossOriginIsolated');
    else failed('crossOriginIsolated', 'false under COOP and COEP');
    await expectOutput(page, 'ls / | wc -l', 'ls / | wc -l', '17');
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
      if (!text.includes('sleep 10^C') && !text.includes('^C')) failed('^C', `no ^C echoed:\n${text}`);
      else ok(`^C (prompt after ${Date.now() - start} ms)`);
    } catch (error) {
      failed('^C', error.message);
    }
    // A paste, as the browser delivers one to xterm.js's textarea.
    try {
      const before = prompts(await screen(page));
      await page.evaluate(() => {
        const data = new DataTransfer();
        data.setData('text/plain', 'echo pas""ted\n');
        document.querySelector('.xterm-helper-textarea').dispatchEvent(new ClipboardEvent('paste', {clipboardData: data, bubbles: true}));
      });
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
    await page.screenshot({path: join(out, 'page.png')});
    console.log(`web: screenshot ${join(out, 'page.png')}`);
    await shell.context.close();
  }

  // Without COOP and COEP: the same page works, not isolated.
  const plain = await startServer(['--no-isolation']);
  servers.push(plain.child);
  const second = await openShell(browser, plain.url, 'not isolated');
  if (second) {
    if (!(await second.page.evaluate(() => self.crossOriginIsolated))) ok('not isolated: crossOriginIsolated false');
    else failed('not isolated', 'crossOriginIsolated without the headers');
    await expectOutput(second.page, 'not isolated: ls / | wc -l', 'ls / | wc -l', '17');
    await second.context.close();
  }

  // ?wisp= and ?dns= (refactor/40-wisp.md): the shell's network goes through a Wisp relay (the
  // Node one, here) over the browser's WebSocket, to an HTTP server on this machine by a name only
  // the relay knows.
  const web = createHttp((request, response) => response.end(`hello from ${request.url}\n`));
  await new Promise(resolve => web.listen(0, '127.0.0.1', resolve));
  const relay = await startRelay({port: 0, token: 'page', allow: ['127.0.0.1'], map: {'web.test': '127.0.0.1'}});
  const query = `?wisp=${encodeURIComponent(`${relay.url}?token=page`)}&dns=${encodeURIComponent('localhost answer:127.0.0.1,::1; fake-ip')}`;
  const third = await openShell(browser, plain.url + query, 'wisp');
  if (third) {
    await expectOutput(third.page, 'wisp: wget through the relay', `wget -q -O- http://web.test:${web.address().port}/page`,
                       'hello from /page');
    await third.context.close();
  }
  await relay.close();
  web.close();
} catch (error) {
  failed('page', error.stack);
} finally {
  await browser.close();
  for (const child of servers) child.kill();
}
process.exit(failures ? 1 : 0);
