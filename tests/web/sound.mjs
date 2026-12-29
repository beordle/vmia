// The guest's sound in the browser page (refactor/62-audio.md, section 4): serves DIR, a page built by
// runtime/tools/build_web.sh whose root has COMMAND, runs COMMAND in the page's shell and looks at what
// the page plays, tapped where it goes to the loudspeaker.
//
//   node tests/web/sound.mjs PLAYWRIGHT DIR COMMAND SECONDS HZ [ENGINE...]
//
// SECONDS and HZ: how long COMMAND's sound lasts, and its pitch in the left channel (0: any). Each
// engine plays it cross-origin isolated (vmia-mt.wasm) and not. Exits 1 when a sound is wrong.
import {spawn} from 'node:child_process';
import {createRequire} from 'node:module';
import {fileURLToPath} from 'node:url';

const [playwright, dir, command, seconds, hz, ...engines] = process.argv.slice(2);
const browsers = createRequire(import.meta.url)(playwright);
const serve = fileURLToPath(new URL('../../runtime/embed/web/serve.mjs', import.meta.url));

async function server(port, isolated) {
  const child = spawn(process.execPath, [serve, dir, '--port', String(port), ...(isolated ? [] : ['--no-isolation'])],
    {stdio: ['ignore', 'pipe', 'inherit']});
  await new Promise(resolve => child.stdout.once('data', resolve));
  return child;
}

// Records what reaches any AudioContext's destination, from the first sample that is not silence.
const tap = () => {
  const connect = AudioNode.prototype.connect;
  AudioNode.prototype.connect = function (to, ...rest) {
    if (to === this.context.destination && !globalThis.heard) {
      const heard = globalThis.heard = {rate: this.context.sampleRate, left: []};
      const recorder = this.context.createScriptProcessor(4096, 2, 1);
      recorder.onaudioprocess = ({inputBuffer}) => {
        const block = inputBuffer.getChannelData(0);
        if (heard.left.length || block.some(value => value)) heard.left.push(...block);
      };
      connect.call(this, recorder);
      connect.call(recorder, to);
    }
    return connect.call(this, to, ...rest);
  };
};

let failed = false, port = 8300 + process.pid % 500;
for (const engine of engines.length ? engines : ['chromium']) for (const isolated of [true, false]) {
  const child = await server(++port, isolated);
  const browser = await browsers[engine].launch();
  const name = `${engine}, ${isolated ? 'isolated' : 'not isolated'}`;
  try {
    const page = await browser.newPage();
    await page.addInitScript(tap);
    await page.goto(`http://127.0.0.1:${port}/`);
    await page.waitForFunction(() => /[#$] *$/m.test(globalThis.vmiaScreen?.() ?? ''), null, {timeout: 60000});
    const threads = await page.evaluate(() => crossOriginIsolated);
    await page.locator('#terminal').click();
    await page.keyboard.type(`${command}; echo DONE $?\n`);
    await page.waitForFunction(() => /^DONE \d+/m.test(globalThis.vmiaScreen()), null, {timeout: (Number(seconds) + 40) * 1000});
    const status = await page.evaluate(() => globalThis.vmiaScreen().match(/^DONE (\d+)/m)[1]);
    await page.waitForTimeout(700);
    const {stats, heard} = await page.evaluate(() => ({stats: globalThis.vmiaAudio.stats, heard: globalThis.heard}));
    const left = heard?.left ?? [], rate = heard?.rate ?? 1;
    let last = left.length;
    while (last && Math.abs(left[last - 1]) < 1e-3) --last;
    // Its 10 ms pieces that are silent, between the first and the last that are not.
    let silent = 0, begun = left.findIndex(value => Math.abs(value) > 1e-3), crossings = 0;
    for (let at = begun; at + rate / 100 < last; at += rate / 100)
      if (left.slice(at, at + rate / 100).every(value => Math.abs(value) < 1e-3)) ++silent;
    for (let i = begun + 1; i < last; ++i) if (left[i - 1] < 0 && left[i] >= 0) ++crossings;
    const length = (last - begun) / rate, pitch = crossings / (length - silent / 100);
    const good = status === '0' && Math.abs(length - silent / 100 - seconds) < 0.05 * seconds &&
      (!Number(hz) || Math.abs(pitch - hz) < 0.02 * hz) && threads === isolated;
    failed ||= !good;
    console.log(`${name}: ${good ? 'ok' : 'WRONG'}: status ${status}, heard ${length.toFixed(3)} s, ${silent * 10} ms of it silent, ` +
      `${pitch.toFixed(1)} Hz, ${stats.breaks} breaks, lead ${Math.round(stats.lead * 1000)} ms, context ${stats.state}`);
    if (!good) console.log(await page.evaluate(() => globalThis.vmiaScreen()));
  } finally {
    await browser.close();
    child.kill();
  }
}
process.exit(failed ? 1 : 0);
