// The desktop's input (runtime/embed/web/input.mjs) in each browser, without vmia: real keys, clicks, a
// composition (Chromium's DevTools protocol), a real paste and a real pointer lock, and the messages that the
// guest's side would get. tests/web/page.mjs does the same through the guest's compositor.
//
//   node tests/web/input.mjs PLAYWRIGHT_DIR
//
// ENGINES picks some of chromium,firefox,webkit; an engine that is not installed is said and skipped.
import {createServer} from 'node:http';
import {readFileSync} from 'node:fs';
import {join} from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';

const playwright = await import(pathToFileURL(join(process.argv[2], 'index.mjs')).href);
const web = fileURLToPath(new URL('../../runtime/embed/web/', import.meta.url));
const PAGE = `<!doctype html><style>body{margin:0}#screen{position:relative;width:600px;height:400px;outline:none}</style>
<div id="screen" tabindex="0"><canvas width="600" height="400"></canvas></div><input id="other">
<script type="module">
import {PageInput} from './input.mjs';
const log = globalThis.log = [], screen = document.getElementById('screen');
globalThis.input = new PageInput(screen, message => {
  if (message.type === 'key') log.push((message.pressed ? '+' : '-') + message.code + (message.ctrl ? ' ctrl' : '') + (message.shift ? ' shift' : ''));
  else if (message.type === 'pointer' || message.type === 'leave') globalThis.moved = (globalThis.moved ?? 0) + 1;
  else if (message.png) log.push('clipboard png ' + message.png.length);
  else log.push([message.type, ...Object.entries(message).filter(([key]) => key !== 'type').map(([, value]) => value)].join(' '));
}, {platform: new URLSearchParams(location.search).get('platform') ?? 'Linux'});
globalThis.wants = (text, lock = 0) => input.seat({text, lock, cursor: 'default'});
globalThis.ready = true;
</script>`;
const server = createServer((request, response) => {
  const name = new URL(request.url, 'http://x').pathname.slice(1);
  if (name.endsWith('.mjs')) response.setHeader('content-type', 'text/javascript').end(readFileSync(join(web, name)));
  else response.setHeader('content-type', 'text/html').end(PAGE);
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const url = `http://127.0.0.1:${server.address().port}/`; // 127.0.0.1 is a secure context

let failed = 0;
const caret = {id: 7, x: 100, y: 120, width: 1, height: 20, caret: true, purpose: 0};
const nowhere = {...caret, x: 0, y: 0, width: 0, height: 0, caret: false};

for (const engine of (process.env.ENGINES || 'chromium,firefox,webkit').split(',')) {
  let browser;
  try {
    browser = await playwright[engine].launch();
  } catch (error) {
    console.log(`input: ${engine}: skipped: ${/Executable doesn't exist/.test(error.message) ? `${engine} not installed` : error.message.split('\n')[0]}`);
    continue;
  }
  const context = await browser.newContext();
  // What Chromium with a window gives after a key or a click, and headless only so.
  if (engine === 'chromium') await context.grantPermissions(['clipboard-write']);
  const page = await context.newPage();
  const fresh = async (query = '') => {
    await page.goto(url + query);
    await page.waitForFunction(() => globalThis.ready);
    await page.click('#screen');
    await page.evaluate(() => { log.length = 0; });
  };
  // Without the last preview of what is then committed: some browsers send it, some do not.
  const took = async () => { await page.waitForTimeout(300); return page.evaluate(() => log.splice(0).filter(
    (line, at, all) => !(line.startsWith('ime_preedit') && all[at + 1] === line.replace('preedit', 'commit')))); };
  const check = (what, got, wanted) => {
    const same = JSON.stringify(got) === JSON.stringify(wanted);
    if (!same) ++failed;
    console.log(`input: ${engine}: ${what}${same ? ' ok' : `: FAILED: ${JSON.stringify(got)}, not ${JSON.stringify(wanted)}`}`);
  };
  const wants = text => globalThis.wants(text); // runs in the page
  const focused = () => page.evaluate(() => document.activeElement.id);
  const wasd = ['+KeyW', '-KeyW', '+KeyA', '-KeyA'];

  await fresh();
  check('no text input: the screen has the keys', await focused(), 'screen');
  await page.keyboard.press('w'), await page.keyboard.press('a');
  check('no text input: keys', await took(), wasd);

  await page.evaluate(wants, nowhere);
  check('a window that says it takes text and not where: still keys only', await focused(), 'screen');
  await page.evaluate(wants, {...caret, purpose: 8});
  check('a password: no input method', await focused(), 'screen');

  await page.evaluate(wants, caret);
  check('a caret: the field has the keys', await focused(), 'screenText');
  await page.keyboard.press('w'), await page.keyboard.press('a');
  check('text input: a US key is that key', await took(), wasd);
  await page.keyboard.press('Shift+Digit1'), await page.keyboard.press('Enter'), await page.keyboard.press('Backspace');
  check('text input: a shifted key, Enter, Backspace', await took(),
        ['+ShiftLeft shift', '+Digit1 shift', '-Digit1 shift', '-ShiftLeft', '+Enter', '-Enter', '+Backspace', '-Backspace']);
  await page.keyboard.insertText('冒险岛');
  check('text with no key', await took(), ['ime_commit 7 冒险岛']);
  check('the field stays empty', await page.evaluate(() => document.getElementById('screenText').value), '');
  await page.keyboard.down('d'), await page.click('#other');
  check('the keyboard elsewhere: no key stays held', (await took()).at(-1), 'keys_up');
  await page.keyboard.up('d'), await page.click('#screen');
  check('and back', await focused(), 'screenText');
  await page.evaluate(() => { input.method = 'off'; });
  check('the input method off', await focused(), 'screen');
  await page.evaluate(wants, nowhere), await page.evaluate(() => { input.method = 'on'; });
  check('the input method on, without a caret', await focused(), 'screenText');
  await page.evaluate(() => { input.method = 'auto'; });
  await took();

  if (engine === 'chromium') {
    await page.evaluate(wants, caret);
    const devtools = await context.newCDPSession(page);
    const compose = text => devtools.send('Input.imeSetComposition', {text, selectionStart: text.length, selectionEnd: text.length});
    await compose('ni'), await compose('ni hao');
    await devtools.send('Input.insertText', {text: '你好'});
    check('a composition', await took(), ['ime_preedit 7 ni', 'ime_preedit 7 ni hao', 'ime_commit 7 你好']);
    await compose('wo'), await compose('');
    check('a composition given up', (await took()).slice(0, 2), ['ime_preedit 7 wo', 'ime_preedit 7 ']);
    await page.keyboard.press('b');
    check('a key after it', await took(), ['+KeyB', '-KeyB']);
    await compose('ha');
    await page.evaluate(wants, {...caret, id: 9});
    await devtools.send('Input.insertText', {text: '哈'});
    check('text goes to the window it was composed for', (await took()).at(-1), 'ime_commit 7 哈');
  } else {
    console.log(`input: ${engine}: compositions not tried: Playwright has none there`);
  }

  // Copied from a field by the browser itself, pasted by the browser itself.
  for (const [name, seated] of [['without text input', null], ['with it', caret]]) {
    await fresh();
    await page.evaluate(wants, seated);
    const text = `粘贴 ${name}`;
    await page.fill('#other', text), await page.focus('#other');
    await page.keyboard.press('Control+A'), await page.keyboard.press('Control+C');
    await page.click('#screen'), await took();
    await page.keyboard.press('Control+V');
    check(`paste ${name}: the text before the key`, await took(),
          ['+ControlLeft ctrl', `clipboard ${text}`, '+KeyV ctrl', '-KeyV ctrl', '-ControlLeft']);
    check(`paste ${name}: the keyboard back`, await focused(), seated ? 'screenText' : 'screen');
    await page.keyboard.press('Control+V');
    check(`paste ${name}: the same again is no news`, await took(), ['+ControlLeft ctrl', '+KeyV ctrl', '-KeyV ctrl', '-ControlLeft']);
  }
  await page.evaluate(() => input.clipboard({text: '来自程序'}));
  await page.keyboard.press('ArrowUp'), await took(); // a browser that wanted a key first
  await page.fill('#other', ''), await page.focus('#other');
  await page.keyboard.press('Control+V');
  check('copied in the guest, pasted in the page', await page.inputValue('#other'), '来自程序');

  await fresh('?platform=MacIntel');
  await page.evaluate(() => {
    const key = (type, code, key) => document.activeElement.dispatchEvent(
      new KeyboardEvent(type, {code, key, metaKey: type === 'keydown' || code !== 'MetaLeft', bubbles: true, cancelable: true}));
    key('keydown', 'MetaLeft', 'Meta'), key('keydown', 'KeyC', 'c'), key('keyup', 'MetaLeft', 'Meta');
  });
  check('Command+C on a Mac', await took(), ['+MetaLeft', '-MetaLeft', '+ControlLeft ctrl', '+KeyC ctrl', '-KeyC ctrl', '-ControlLeft']);

  await fresh();
  await page.mouse.down(), await page.mouse.down({button: 'right'}), await page.mouse.up({button: 'right'}), await page.mouse.up();
  check('two buttons at once', await took(), ['button 0 true', 'button 2 true', 'button 2 false', 'button 0 false']);

  await page.evaluate(() => wants(null, 5));
  await page.waitForTimeout(100), await page.mouse.click(300, 200);
  const first = await took();
  if (!first.includes('pointer_locked 5 true')) {
    console.log(`input: ${engine}: pointer lock: this headless browser gives none: not tried (${JSON.stringify(first)})`);
  } else {
    await page.evaluate(() => { moved = 0; });
    await page.mouse.move(320, 190);
    check('locked: how far the mouse went, not where it is', [(await took()).filter(line => line.startsWith('relative')).length > 0,
          await page.evaluate(() => moved)], [true, 0]);
    await page.evaluate(() => { wants(null, 0), wants(null, 5); });
    check('let go of and asked for again at once: it is told that it has it', await took(), ['pointer_locked 5 true']);
    await page.evaluate(() => wants(null, 0));
    check('the program lets go', await took(), ['pointer_locked 5 false']);
    await page.evaluate(() => wants(null, 5));
    await page.waitForTimeout(100), await page.mouse.click(300, 200), await took();
    await page.evaluate(() => document.exitPointerLock()); // as Esc does
    check('the person lets go: Esc reaches the program', await took(), ['pointer_locked 5 false', '+Escape', '-Escape']);
    await page.waitForTimeout(1500), await page.mouse.click(300, 200);
    check('a click locks it again', (await took()).includes('pointer_locked 5 true'), true);
  }
  await browser.close();
}
server.close();
process.exit(failed ? 1 : 0);
