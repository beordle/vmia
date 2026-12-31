// The GPU's state through a snapshot (refactor/63-gpu-snapshot.md): guest_stream.c draws in the page's shell. Once
// without a break; once saved half way with the page's Save, after which the page goes on, and once from that file in a
// new page, whose renderer and GL contexts are new. Every texture must hold the same at the end of all three. Of every
// second seed that new page has a Mac's limits (metal.mjs), which are lower than this GPU's.
//
//   node tests/gpu/web_restore.mjs PLAYWRIGHT DIR SEEDS [GPU]
//
// DIR: a page built by runtime/tools/build_web.sh whose root has /usr/local/bin/guest_stream. Exits 1 on a difference.
import {spawn} from 'node:child_process';
import {mkdtempSync, rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';
import {asMetal} from './metal.mjs';

const [playwright, dir, seeds, gpu = 'webgl2'] = process.argv.slice(2);
const {chromium} = await import(pathToFileURL(join(playwright, 'index.mjs')));
const serve = fileURLToPath(new URL('../../runtime/embed/web/serve.mjs', import.meta.url));
const work = mkdtempSync(join(tmpdir(), 'vmia-gpu-'));
let port = 8900 + process.pid % 500, failed = 0;

const screen = page => page.evaluate(() => globalThis.vmiaScreen());
async function until(page, pattern, seconds) {
  try {
    await page.waitForFunction(source => new RegExp(source, 'm').test(globalThis.vmiaScreen?.() ?? ''), pattern, {timeout: seconds * 1000});
  } catch {
    throw new Error(`no ${pattern} in ${seconds} s; the screen:\n${await screen(page)}`);
  }
}
async function opened(browser, url, metal = false) {
  const page = await browser.newPage();
  if (metal) await asMetal(page.context());
  page.on('dialog', dialog => dialog.accept());
  page.on('pageerror', error => console.log(`  page: ${error}`));
  await page.goto(url);
  await until(page, '[#$] *$', 90);
  return page;
}
async function command(page, text) {
  await page.locator('#terminal').click();
  await page.keyboard.type(`${text}\n`);
}
const lines = async page => (await screen(page)).split('\n').map(line => line.trim()).filter(line => /^(new|half|end) /.test(line));

// The rest of the program, once it waits.
async function rest(page) {
  await command(page, '');
  await until(page, '^DONE|error|[Tt]erminated|EXECBUFFER', 120);
  return (await lines(page)).filter(line => line.startsWith('end'));
}

async function through(browser, url, seed, save, metal) {
  let page = await opened(browser, url);
  try {
    await command(page, `clear; guest_stream ${seed} 4 250`);
    await until(page, '^HALF', 120);
    const before = await lines(page);
    let size = 0, on;
    if (save) {
      const download = page.waitForEvent('download', {timeout: 120000}).catch(() => null);
      await page.click('#saveBtn');
      await page.waitForFunction(() => globalThis.vmiaLastSaved || /no snapshot|failed/.test(document.querySelector('#status').textContent),
        null, {timeout: 120000});
      if (!await page.evaluate(() => globalThis.vmiaLastSaved)) throw new Error(await page.textContent('#status'));
      const file = join(work, `${seed}.vmia-snap`);
      await (await download).saveAs(file);
      size = await page.evaluate(() => globalThis.vmiaLastSaved.size);
      on = await rest(page);
      await page.close();
      page = await opened(browser, url, metal);
      await page.setInputFiles('#loadFile', file);
      await page.waitForFunction(() => globalThis.vmiaLoaded, null, {timeout: 120000});
      const loaded = await page.evaluate(() => globalThis.vmiaLoaded);
      if (loaded.error) throw new Error(`load: ${loaded.error}`);
    }
    return {lines: [...before, ...await rest(page)], on, size};
  } finally {
    await page.close();
  }
}

for (const isolated of [true, false]) {
  const child = spawn(process.execPath, [serve, dir, '--port', String(++port), ...(isolated ? [] : ['--no-isolation'])],
    {stdio: ['ignore', 'pipe', 'inherit']});
  await new Promise(resolve => child.stdout.once('data', resolve));
  const browser = await chromium.launch();
  const url = `http://127.0.0.1:${port}/?gpu=${gpu}`, name = `${gpu}, ${isolated ? 'isolated' : 'not isolated'}`;
  try {
    for (let seed = 1; seed <= Number(seeds); ++seed) {
      try {
        const metal = gpu === 'webgl2' && seed % 2 === 0;
        const whole = await through(browser, url, seed, false), saved = await through(browser, url, seed, true, metal);
        const textures = whole.lines.filter(line => /^(half|end) \d/.test(line)).flatMap(line => line.split(' ').slice(2));
        const good = whole.lines.length === 15 && whole.lines.join() === saved.lines.join() &&
          whole.lines.slice(10).join() === saved.on.join() && new Set(textures).size > 16;
        failed += !good;
        console.log(`gpu restore: ${name}, seed ${seed}${metal ? ', on to a Mac\'s limits' : ''}: ${good ? 'ok' : 'WRONG'} (${new Set(textures).size} contents, ` +
          `${(saved.size / 1048576).toFixed(1)} MiB)`);
        if (!good) whole.lines.forEach((line, i) => {
          if (line !== saved.lines[i]) console.log(`  - ${line}\n  + ${saved.lines[i]} (restored)`);
          if (i >= 10 && line !== saved.on[i - 10]) console.log(`  - ${line}\n  + ${saved.on[i - 10]} (gone on after the save)`);
        });
      } catch (error) {
        ++failed;
        console.log(`gpu restore: ${name}, seed ${seed}: FAILED: ${error.message}`);
      }
    }
  } finally {
    await browser.close();
    child.kill();
  }
}
rmSync(work, {recursive: true, force: true});
process.exit(failed ? 1 : 0);
