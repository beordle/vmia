import { chromium } from '/Users/skipzhang/code/opencraft/node_modules/playwright/index.mjs';

const URL = process.argv[2] || 'http://127.0.0.1:8093/?gui=/bin/gpu_probe';
const MAX_SEC = Number(process.argv[3] || 90);

const browser = await chromium.launch({
  channel: 'chrome',
  headless: true,
  args: ['--enable-unsafe-webgpu', '--ignore-gpu-blocklist'],
});
const context = await browser.newContext({ viewport: { width: 800, height: 600 } });
const page = await context.newPage();

await page.addInitScript(() => {
  window.__vmiaLog = '';
  const dec = new TextDecoder();
  const OrigWorker = window.Worker;
  window.Worker = function(...args) {
    const w = new OrigWorker(...args);
    w.addEventListener('message', ev => {
      const d = ev.data;
      if (!d) return;
      if (d.type === 'output' && d.bytes) {
        window.__vmiaLog += dec.decode(new Uint8Array(d.bytes), { stream: true });
      } else if (d.type === 'error' || d.type === 'fatal') {
        window.__vmiaLog += `\n[WORKER ${d.type.toUpperCase()}] ${d.text || ''}\n`;
      } else if (d.type === 'exit') {
        window.__vmiaLog += `\n[WORKER EXIT status=${d.status ?? d.code ?? '?'}]\n`;
      }
    });
    return w;
  };
  window.Worker.prototype = OrigWorker.prototype;
});

let gpuErrors = 0;
page.on('console', msg => {
  const t = msg.text();
  if (t.includes('WebGPU') || t.includes('naga') || t.includes('NAGA') || (msg.type() === 'error' && !t.includes('404'))) {
    if (msg.type() === 'error') gpuErrors++;
    console.log(`[CONSOLE ${msg.type()}] ${t}`);
  }
});
page.on('pageerror', err => { gpuErrors++; console.log(`[PAGEERROR] ${err}`); });

await page.goto(URL, { waitUntil: 'domcontentloaded' });
const start = Date.now();
let prevLen = 0;
let summary = null;

while ((Date.now() - start) / 1000 < MAX_SEC) {
  await page.waitForTimeout(500);
  const log = await page.evaluate(() => window.__vmiaLog || '');
  if (log.length > prevLen) {
    const chunk = log.slice(prevLen);
    prevLen = log.length;
    process.stdout.write(chunk);
  }
  const sm = log.match(/\[PROBE SUMMARY\] PASS=(\d+) FAIL=(\d+) TOTAL=(\d+)/);
  if (sm) {
    summary = { pass: Number(sm[1]), fail: Number(sm[2]), total: Number(sm[3]) };
    await page.waitForTimeout(500);
    break;
  }
  if (log.includes('[WORKER EXIT') || log.includes('[WORKER FATAL')) break;
}

const elapsed = ((Date.now() - start) / 1000).toFixed(1);
console.log(`\n=== GPU PROBE DONE in ${elapsed}s (gpuErrors=${gpuErrors}, summary=${JSON.stringify(summary)}) ===`);
await browser.close();
process.exit(summary && summary.fail === 0 && gpuErrors === 0 ? 0 : 1);
