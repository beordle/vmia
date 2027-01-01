// The cover of a page that is one program's own (runtime/embed/web/app.mjs) on a slow line: it stays as long
// as the snapshot the program goes on from still comes, whatever the time, and says how much is there and
// when nothing comes; then it goes as on a fast one. In headless Chromium, with a clock of the test's own.
//
//   node tests/web/cover.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createServer} from 'node:http';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);
const web = new URL('../../runtime/embed/web/', import.meta.url);
const types = {'/': 'text/html', '/app.mjs': 'text/javascript', '/app.css': 'text/css'};
const server = createServer(({url}, response) => {
  response.writeHead(types[url] ? 200 : 404, {'content-type': types[url] ?? 'text/plain'});
  response.end(url === '/' ? '<!doctype html><link rel="stylesheet" href="app.css"><body><canvas id="screen" tabindex="0"></canvas>'
    : types[url] ? readFileSync(new URL(url.slice(1), web)) : '');
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch();
try {
  const context = await browser.newContext();
  const page = await context.newPage();
  await page.clock.install({time: 0});
  // A program that wants 10 frames a second and takes 20 s, 60 at most, as it starts anew.
  const start = async (query = 'restore=x') => {
    await page.goto(`http://127.0.0.1:${server.address().port}/`);
    await page.evaluate(async query => {
      const {AppView} = await import('./app.mjs');
            const screen = document.getElementById('screen');
      globalThis.app = new AppView({name: 'P', lang: 'en', warm: {rate: 10, seconds: 20, most: 60}}, {query}, {screen, log: {element: document.createElement('div')}});
      globalThis.blocks = {size: 0, blockSize: 1e6, sourceSize: 1e8 - 5};
      globalThis.total = 0;
    }, query);
    await page.click('#appWindow');
  };
  // `seconds` go by, with so many blocks and frames more in each.
  // `sleep`: the worker sleeps, and tells its frames that much later.
  const pass = async (seconds, {blocks = 0, frames = 0, sleep = 0} = {}) => {
    for (let i = 0; i < seconds; ++i) {
      if (sleep) await page.clock.runFor(sleep * 1000);
      await page.evaluate(([b, f]) => {
        blocks.size = Math.min(100, blocks.size + b);
        app.frames(total += f);
      }, [blocks, frames]);
      await page.clock.runFor(1000);
    }
    return page.evaluate(() => {
      const line = document.getElementById('appComing');
      return {inside: document.getElementById('cover').classList.contains('gone'),
        says: document.querySelector('#cover .fact').textContent, beside: line.hidden ? null : line.textContent,
        bar: +/scaleX\((.*)\)/.exec(document.querySelector('#cover .bar i').style.transform)[1]};
    });
  };

  const coming = () => page.evaluate(() => app.coming(blocks));
  await start();
  const before = await pass(30); // it is not known yet how much comes
  assert.ok(before.bar <= 0.3, JSON.stringify(before));
  await coming();
  await pass(1, {frames: 1}); // the picture it was saved with
  assert.ok((await pass(1)).bar >= before.bar);
  // A few frames after each sleep of the worker are not a program that draws as fast as it should.
  assert.ok(!(await pass(5, {frames: 12, sleep: 10})).inside);
  let now = await pass(99, {blocks: 0.5});
  assert.ok(!now.inside && now.bar < 0.65, JSON.stringify(now));
  assert.match(now.says, /^50 of 100 MB · about 3 min to go$/);
  now = await pass(45);
  assert.equal(now.says, '50 of 100 MB · nothing comes from the network, trying again');
  now = await pass(1, {blocks: 1});
  assert.match(now.says, /^51 of 100 MB · about \d min to go$/);
  await context.setOffline(true);
  assert.match((await pass(1)).says, /nothing comes/);
  await context.setOffline(false);
  now = await pass(50, {blocks: 1});
  assert.ok(!now.inside && !/MB/.test(now.says), JSON.stringify(now));
  // All is there: it has `most` from now on to draw as fast as it should.
  assert.ok(!(await pass(50)).inside && (await pass(15)).inside);

  // A slow visit says nothing of how long the next takes.
  assert.equal(await page.evaluate(() => localStorage.getItem('vmia.app..took')), '60');
  await page.evaluate(() => localStorage.clear());

  // The line is gone for so long that nobody asks any more: what is missing comes as it is used.
  await start();
  await coming();
  now = await pass(10, {blocks: 2, frames: 5});
  assert.ok(!now.inside);
  assert.ok(!(await pass(300, {frames: 5})).inside && (await pass(170, {frames: 5})).inside);
  await page.evaluate(() => localStorage.clear());

  // On a fast line it goes in as soon as it draws. What is still to come is said only while it stands still.
  await start();
  await coming();
  now = await pass(4, {blocks: 10, frames: 30});
  assert.ok(now.inside && now.beside === null, JSON.stringify(now));
  assert.equal((await pass(2)).beside, '40 of 100 MB · the program goes on as it comes');
  assert.equal((await pass(1, {frames: 30})).beside, null);
  assert.equal((await pass(3, {blocks: 20})).beside, null);

  // With no snapshot to wait for: as before, `most` at most. A request made again is said until it is answered.
  await page.evaluate(() => localStorage.clear());
  await start('');
  await page.evaluate(() => app.waiting(true));
  assert.match((await pass(1)).says, /nothing comes/);
  await page.evaluate(() => app.waiting(false));
  assert.match((await pass(1, {frames: 1})).says, /^about \d+ s to go$/);
  assert.ok(!(await pass(50)).inside && (await pass(15)).inside);
  // Of a snapshot too large to come whole the cover knows nothing: as without one.
  await start();
  await page.evaluate(() => app.coming(null));
  now = await pass(30, {frames: 1});
  assert.ok(!now.inside && now.bar > 0.5 && !/MB/.test(now.says), JSON.stringify(now));
  console.log('web: cover: stays while the snapshot comes, and says how far it is ok');
} finally {
  await browser.close();
  server.close();
}
