// The wisp.me homepage (website/) in headless Chromium, through its own Worker (website/worker.mjs)
// with a stand-in for the static assets binding: both languages at a phone's width (390 px) and a
// desktop's (1280 px). Each must load with no console error, no failed request and no request off
// the page's origin (the content security policy is the Worker's), fit the width with no sideways
// scrolling, carry the install commands README.md gives, the links the launch depends on, a working
// language switch, Copy buttons that copy, and a counter that stands still under
// prefers-reduced-motion; its tables scroll in their own boxes with the first column held, and its
// three diagrams fit the screen with text no smaller than 9 px. With SHOTS_DIR it also saves full-page screenshots (390x844 at device
// scale factor 2, and 1440x900) of both languages there.
//
//   node tests/website/home.mjs PLAYWRIGHT_DIR SITE_DIR [SHOTS_DIR]
//
// SITE_DIR is website/build.py's output. Run by check H (tests/web/run.sh). Exits 1 on a failure.
import {createServer} from 'node:http';
import {readFile, mkdir} from 'node:fs/promises';
import {Readable} from 'node:stream';
import path from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';

const [playwrightDir, siteDir, shotsDir] = process.argv.slice(2);
if (!playwrightDir || !siteDir) {
    console.error('usage: node tests/website/home.mjs PLAYWRIGHT_DIR SITE_DIR [SHOTS_DIR]');
    process.exit(2);
}
const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const {chromium} = await import(pathToFileURL(path.join(playwrightDir, 'index.mjs')).href);
const worker = (await import(pathToFileURL(path.join(repo, 'website/worker.mjs')).href)).default;

const TYPES = {html: 'text/html; charset=utf-8', css: 'text/css; charset=utf-8',
               js: 'text/javascript; charset=utf-8', svg: 'image/svg+xml'};
// Workers' static assets as wrangler.jsonc configures them (html_handling auto-trailing-slash):
// /dir/ is dir/index.html, /dir redirects to /dir/.
const ASSETS = {
    async fetch(request) {
        const url = new URL(request.url);
        let file = decodeURIComponent(url.pathname);
        if (file.split('/').includes('..')) return new Response('not found', {status: 404});
        if (file.endsWith('/')) file += 'index.html';
        try {
            const body = await readFile(path.join(siteDir, file));
            return new Response(request.method === 'HEAD' ? null : body,
                                {headers: {'content-type': TYPES[file.split('.').pop()] ?? 'application/octet-stream'}});
        } catch {
            try {
                await readFile(path.join(siteDir, file, 'index.html'));
                return new Response(null, {status: 307, headers: {location: `${url.pathname}/`}});
            } catch {
                return new Response('not found', {status: 404});
            }
        }
    },
};

const server = createServer(async (req, res) => {
    const request = new Request(`http://${req.headers.host}${req.url}`, {method: req.method});
    const response = await worker.fetch(request, {ASSETS});
    res.writeHead(response.status, Object.fromEntries(response.headers));
    if (response.body) Readable.fromWeb(response.body).pipe(res); else res.end();
});
await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
const origin = `http://127.0.0.1:${server.address().port}`;

// The commands as README.md gives them: the page must say the same.
const readme = await readFile(path.join(repo, 'README.md'), 'utf8');
// The comparison's sources (tests/website/test_home.py's SOURCES): each project's own documentation.
const SOURCES = /^https:\/\/(docs\.docker\.com|learn\.microsoft\.com|www\.virtualbox\.org|cheerpx\.io|emscripten\.org|docs\.wasmtime\.dev|man\.archlinux\.org|github\.com)\//;
const COMMANDS = ['curl -fsSL https://play.wisp.me/install.sh | sh', 'irm https://play.wisp.me/install.ps1 | iex',
                  'npm install @vmia/runtime'];
for (const command of COMMANDS) {
    const escaped = command.replace(/\|/g, '\\|');
    if (!readme.includes(command) && !readme.includes(escaped)) {
        console.error(`home: README.md no longer gives \`${command}\`: update tests/website/home.mjs and the page`);
        process.exit(1);
    }
}

let failures = 0;
const fail = (what) => {
    failures += 1;
    console.log(`home: FAIL ${what}`);
};

const browser = await chromium.launch();
const PAGES = [{path: '/', lang: 'en', other: '/zh/', copied: 'Copied'},
               {path: '/zh/', lang: 'zh-Hans', other: '/', copied: '已复制'}];
const VIEWPORTS = [{name: '390', viewport: {width: 390, height: 844}, deviceScaleFactor: 2, isMobile: true, hasTouch: true},
                   {name: '1280', viewport: {width: 1280, height: 800}, deviceScaleFactor: 1}];

async function open(page, url) {
    const problems = [];
    page.on('console', (message) => {
        if (message.type() === 'error' || message.type() === 'warning') problems.push(`console ${message.type()}: ${message.text()}`);
    });
    page.on('pageerror', (error) => problems.push(`page error: ${error.message}`));
    page.on('requestfailed', (request) => problems.push(`request failed: ${request.url()}`));
    page.on('response', (response) => {
        if (response.status() >= 400) problems.push(`${response.status()}: ${response.url()}`);
    });
    page.on('request', (request) => {
        if (!request.url().startsWith(origin) && !request.url().startsWith('data:')) problems.push(`off-site request: ${request.url()}`);
    });
    await page.goto(url, {waitUntil: 'networkidle'});
    return problems;
}

for (const {name, ...options} of VIEWPORTS) {
    for (const {path: at, lang, other, copied} of PAGES) {
        const label = `${lang} ${name}px`;
        const context = await browser.newContext({...options, reducedMotion: 'reduce'});
        await context.grantPermissions(['clipboard-read', 'clipboard-write'], {origin});
        const page = await context.newPage();
        const problems = await open(page, `${origin}${at}`);
        const facts = await page.evaluate((screenWidth) => ({
            lang: document.documentElement.lang,
            title: document.title,
            h1: document.querySelector('h1')?.innerText ?? '',
            // Wider than the screen (a phone zooms out to fit, so innerWidth is not the screen's).
            wide: [...document.querySelectorAll('body *')]
                .filter((element) => element.getBoundingClientRect().right > screenWidth + 0.5)
                .filter((element) => { // what a scrolling or clipping box holds is not out
                    for (let up = element.parentElement; up && up !== document.body; up = up.parentElement)
                        if (getComputedStyle(up).overflowX !== 'visible') return false;
                    return true;
                })
                .map((element) => `${element.tagName.toLowerCase()}.${element.className} (${Math.round(element.getBoundingClientRect().right)} px)`),
            width: document.documentElement.scrollWidth,
            primary: document.querySelector('.hero .btn.primary')?.getAttribute('href'),
            secondary: document.querySelector('.hero .btn.secondary')?.getAttribute('href'),
            code: [...document.querySelectorAll('pre code')].map((code) => code.textContent),
            hrefs: [...document.querySelectorAll('a[href]')].map((a) => a.getAttribute('href')),
            // Links made from the comparison's notes, the only place a link may leave the project's sites.
            sourced: [...document.querySelectorAll('[id^="cmp-"] a[href]')].map((a) => a.getAttribute('href')),
            // The tables scroll inside their own box; the page around them must not.
            scrollers: [...document.querySelectorAll('.scroll')].map((box) => ({
                overflow: getComputedStyle(box).overflowX, right: box.getBoundingClientRect().right,
                sticky: getComputedStyle(box.querySelector('tbody th') ?? box).position})),
            // Each diagram fits the screen and keeps its text readable: at least 9 px on the screen.
            diagrams: [...document.querySelectorAll('svg.arch, svg.chart, svg.graph')].map((svg) => {
                const box = svg.getBoundingClientRect();
                const scale = box.width / svg.viewBox.baseVal.width;
                const smallest = Math.min(...[...svg.querySelectorAll('text')].map((t) => parseFloat(getComputedStyle(t).fontSize)));
                return {cls: svg.getAttribute('class'), right: box.right, width: box.width, text: smallest * scale,
                        titled: !!svg.querySelector('title') && !!svg.querySelector('desc')};
            }),
            ids: [...document.querySelectorAll('[id]')].map((element) => element.id),
            tick: document.querySelector('[data-tick]')?.textContent,
            badge: document.querySelector('.badge')?.getAttribute('href'),
            unfilled: document.body.innerHTML.includes('@@'),
            css: getComputedStyle(document.body).backgroundColor,
        }), options.viewport.width);
        for (const problem of problems) fail(`${label}: ${problem}`);
        if (facts.lang !== lang) fail(`${label}: lang is ${facts.lang}`);
        if (!facts.h1.trim()) fail(`${label}: no headline`);
        if (facts.width > options.viewport.width || facts.wide.length)
            fail(`${label}: ${facts.width} px wide, wider than the screen: ${facts.wide.slice(0, 5).join(', ')}`);
        if (facts.css !== 'rgb(10, 10, 10)') fail(`${label}: the style sheet did not apply (${facts.css})`);
        if (facts.unfilled) fail(`${label}: an @@field@@ was left unfilled`);
        if (facts.primary !== 'https://play.wisp.me/') fail(`${label}: the primary button goes to ${facts.primary}`);
        if (facts.secondary !== '#install' || !facts.ids.includes('install')) fail(`${label}: no #install`);
        for (const command of COMMANDS)
            if (!facts.code.includes(command)) fail(`${label}: no \`${command}\``);
        for (const href of ['https://github.com/beordle/vmia', 'https://wisp.me/downloads/',
                            'https://github.com/beordle/vmia/releases', other])
            if (!facts.hrefs.includes(href)) fail(`${label}: no link to ${href}`);
        for (const href of facts.hrefs) {
            if (href.startsWith('#') && !facts.ids.includes(href.slice(1))) fail(`${label}: ${href} names nothing`);
            else if (!href.startsWith('#') && !href.startsWith('/') && !/^https:\/\/((play\.)?wisp\.me|github\.com)\//.test(href) &&
                     !(SOURCES.test(href) && facts.sourced.includes(href)))
                fail(`${label}: a link off the project's sites, not a comparison's source: ${href}`);
        }
        if (facts.scrollers.length < 4) fail(`${label}: ${facts.scrollers.length} scrolling tables, not 4 (three migration groups, the comparison)`);
        for (const box of facts.scrollers) {
            if (box.overflow !== 'auto') fail(`${label}: a table's box does not scroll (${box.overflow})`);
            if (box.right > options.viewport.width + 0.5) fail(`${label}: a table's box ends at ${Math.round(box.right)} px`);
            if (box.sticky !== 'sticky') fail(`${label}: a table's first column is not held (${box.sticky})`);
        }
        if (facts.diagrams.length !== 3) fail(`${label}: ${facts.diagrams.length} diagrams, not 3`);
        for (const d of facts.diagrams) {
            if (d.right > options.viewport.width + 0.5) fail(`${label}: diagram ${d.cls} ends at ${Math.round(d.right)} px`);
            if (d.text < 9) fail(`${label}: diagram ${d.cls}: its smallest text is ${d.text.toFixed(1)} px on the screen`);
            if (!d.titled) fail(`${label}: diagram ${d.cls} has no title and description`);
        }
        if (!/^https:\/\/github\.com\/beordle\/vmia\/(releases\/tag\/v|blob\/main\/CHANGELOG\.md$)/.test(facts.badge ?? ''))
            fail(`${label}: the badge goes to ${facts.badge}`);
        // Reduced motion: the counter does not move.
        await page.waitForTimeout(1300);
        if ((await page.locator('[data-tick]').textContent()) !== facts.tick) fail(`${label}: the counter moved under reduced motion`);
        // Copy: the first command lands on the clipboard.
        await page.locator('button[data-copy]').first().click();
        const clip = await page.evaluate(() => navigator.clipboard.readText()).catch((error) => `(${error.message})`);
        if (clip !== COMMANDS[0]) fail(`${label}: Copy gave ${JSON.stringify(clip)}`);
        if ((await page.locator('button[data-copy]').first().textContent()) !== copied) fail(`${label}: Copy did not say ${copied}`);
        // The language switch.
        await page.locator(`header a[href="${other}"]`).click();
        await page.waitForURL(`${origin}${other}`);
        const switched = await page.evaluate(() => document.documentElement.lang);
        if (switched === lang) fail(`${label}: the language switch stayed in ${lang}`);
        console.log(`home: ${label}: ${problems.length ? 'problems' : 'ok'} (${facts.title})`);
        await context.close();
    }
}

// Without reduced motion the counter runs.
{
    const context = await browser.newContext({viewport: {width: 390, height: 844}});
    const page = await context.newPage();
    await open(page, `${origin}/`);
    const before = await page.locator('[data-tick]').textContent();
    await page.waitForTimeout(2200);
    if ((await page.locator('[data-tick]').textContent()) === before) fail('the counter does not run');
    // /zh redirects to /zh/; a method other than GET and HEAD is refused; the headers are there.
    const zh = await page.request.get(`${origin}/zh`, {maxRedirects: 0});
    if (zh.status() < 300 || zh.status() > 399 || zh.headers().location !== '/zh/') fail(`/zh: ${zh.status()} ${zh.headers().location}`);
    const post = await page.request.post(`${origin}/`);
    if (post.status() !== 405) fail(`POST /: ${post.status()}`);
    const home = await page.request.get(`${origin}/`);
    if (!home.headers()['content-security-policy']?.includes("default-src 'none'")) fail('no content security policy');
    await context.close();
}

if (shotsDir) {
    await mkdir(shotsDir, {recursive: true});
    const SHOTS = [{name: '390x844@2x', viewport: {width: 390, height: 844}, deviceScaleFactor: 2, isMobile: true, hasTouch: true},
                   {name: '1440x900', viewport: {width: 1440, height: 900}, deviceScaleFactor: 1}];
    for (const {name, ...options} of SHOTS) {
        for (const {path: at, lang} of PAGES) {
            const context = await browser.newContext({...options, reducedMotion: 'reduce'});
            const page = await context.newPage();
            await page.goto(`${origin}${at}`, {waitUntil: 'networkidle'});
            const file = path.join(shotsDir, `home-${lang === 'en' ? 'en' : 'zh'}-${name}.png`);
            await page.screenshot({path: file, fullPage: true});
            console.log(`home: screenshot ${file}`);
            await context.close();
        }
    }
}

await browser.close();
server.close();
console.log(failures ? `home: ${failures} failed` : 'home: all passed');
process.exit(failures ? 1 : 0);
