// The desktop (runtime/embed/web/desktop.mjs) without a page or a guest: how large the guest's screen is,
// that a window larger than the page is seen and clicked whole, and what the windows want of the page
// (text, the pointer, a cursor, the clipboard; refactor/40-display.md, 4.2).
//
//   node tests/web/desktop_unit.mjs
import assert from 'node:assert/strict';
import {Desktop} from '../../runtime/embed/web/desktop.mjs';

let posted = [];
globalThis.postMessage = message => { if (message.type === 'seat' || message.type === 'clipboard') posted.push(message); };
let drawn;
const screen = {kind: 'test', lost: false, upload() {}, remove() {}, draw(windows, width, height) { drawn = {windows, width, height}; }};
function desktop(width, height, ratio = 1) {
  const moves = [], sizes = [];
  const vmia = {pointer: (id, x, y) => moves.push([id, Math.round(x), Math.round(y)]), configure: (id, w, h) => sizes.push([id, w, h]),
                focus() {}, leave() {}, button() {}};
  const it = new Desktop(screen, vmia);
  it.input({type: 'screen', width, height, ratio});
  return {it, moves, sizes};
}
const fixed = (width, height) => ({minWidth: width, maxWidth: width, minHeight: height, maxHeight: height});
const show = (it, id, width, height) => it.present(id, new Uint8Array(0), {width, height, stride: width * 4, scale: 1, alpha: false});
const settled = () => new Promise(done => setTimeout(done, 40));

// The guest's screen has the mode every monitor has, however small the page is.
assert.deepEqual(desktop(1440, 648).it.size, {width: 1440, height: 720});
assert.deepEqual(desktop(390, 700).it.size, {width: 1280, height: 720});
assert.deepEqual(desktop(1920, 1080).it.size, {width: 1920, height: 1080});

// A window of one size that the page has no room for: all of it, smaller; the page's points are its own.
{
  const {it, moves} = desktop(1440, 648, 2);
  it.create({id: 1, width: 1280, height: 720, title: '', parent: 0, x: 0, y: 0, limits: fixed(1280, 720)});
  show(it, 1, 1280, 720);
  await settled();
  const [window] = drawn.windows;
  assert.deepEqual([window.width, window.height], [2304, 1296]); // 0.9 of it, two device pixels to one
  assert.ok(window.x >= 0 && window.y >= 0 && window.x + window.width <= drawn.width && window.y + window.height <= drawn.height, JSON.stringify(window));
  it.input({type: 'pointer', x: window.x / 2 + 1151, y: window.y / 2 + 647});
  assert.deepEqual(moves.at(-1), [1, 1279, 719]);
}

// One that grows past the edge goes to where it is seen whole; one that fits is shown as large as it is.
{
  const {it} = desktop(1000, 600);
  it.create({id: 1, width: 200, height: 100, title: '', parent: 0, x: 0, y: 0, limits: fixed(200, 100)});
  show(it, 1, 200, 100);
  await settled();
  const at = drawn.windows[0];
  assert.deepEqual([at.x, at.y, at.width, at.height], [48, 48, 200, 100]);
  show(it, 1, 980, 590);
  await settled();
  assert.deepEqual(drawn.windows[0], {id: 1, x: 20, y: 10, width: 980, height: 590});
}

// A window that takes other sizes is made as large as the page, not as the guest's screen.
{
  const {it, sizes} = desktop(1000, 600);
  it.create({id: 1, width: 1200, height: 700, title: '', parent: 0, x: 0, y: 0});
  assert.deepEqual(sizes, [[1, 1000, 600]]);
}
console.log('desktop: the layout ok');

// What the page is told: the wishes of the window that has the keyboard, each time they change.
const calls = [];
const guest = hostInput => new Proxy({hostInput}, {get: (it, name) => (name in it ? it[name] : (...given) => { calls.push([name, ...given]); })});
const two = hostInput => {
  const it = new Desktop(screen, guest(hostInput));
  it.input({type: 'screen', width: 1000, height: 600, ratio: 1});
  for (const id of [1, 2]) it.create({id, width: 200, height: 100, title: '', parent: 0, x: 0, y: 0, limits: fixed(200, 100)}), show(it, id, 200, 100);
  it.create({id: 3, width: 50, height: 50, title: '', parent: 2, x: 10, y: 10});
  posted = [], calls.length = 0;
  return it;
};
{
  const it = two(true);
  it.input({type: 'pointer', x: 50, y: 50}), it.input({type: 'button', button: 0, pressed: true}), it.input({type: 'button', button: 0, pressed: false});
  it.textInput(2, {enabled: true, hint: 0, purpose: 0});
  it.pointerLock(2, true);
  assert.deepEqual(posted, [], 'a window without the keyboard');
  it.textInput(1, {enabled: true, hint: 0, purpose: 0});
  assert.deepEqual(posted.at(-1), {type: 'seat', text: {id: 1, x: 0, y: 0, width: 0, height: 0, caret: false, purpose: 0}, lock: 0, cursor: 'default'});
  it.imeCursor(1, {x: 20, y: 30, width: 1, height: 16});
  assert.deepEqual(posted.at(-1).text, {id: 1, x: 68, y: 78, width: 1, height: 16, caret: true, purpose: 0});
  it.imeCursor(1, {x: 0, y: 0, width: 0, height: 0});
  assert.equal(posted.at(-1).text.caret, false);
  it.cursorShape(1, 0);
  assert.equal(posted.at(-1).cursor, 'none');
  const told = posted.length;
  it.cursorShape(1, 0);
  assert.equal(posted.length, told, 'nothing new');

  calls.length = 0;
  it.input({type: 'ime_commit', id: 2, text: 'late'});
  it.input({type: 'ime_preedit', id: 1, text: '你'}), it.input({type: 'ime_commit', id: 1, text: '你好'});
  it.input({type: 'clipboard', text: 'x'}), it.input({type: 'key', code: 'KeyV', pressed: true, ctrl: true});
  assert.deepEqual(calls.map(call => call[0]), ['imePreedit', 'imeCommit', 'clipboard', 'key'], 'nothing into another window, the text before the key');
  assert.deepEqual(calls[0], ['imePreedit', 1, '你', 3, 3]);

  // The other window, by a click on it: what it wants. A part of it that wants the pointer wants it too.
  it.input({type: 'pointer', x: 500, y: 300}), it.input({type: 'button', button: 0, pressed: true}), it.input({type: 'button', button: 0, pressed: false});
  assert.deepEqual([posted.at(-1).text?.id, posted.at(-1).lock], [2, 2]);
  it.pointerLock(2, false), it.pointerLock(3, true);
  assert.equal(posted.at(-1).lock, 3);
  calls.length = 0;
  it.input({type: 'pointer_locked', id: 3, held: true});
  it.input({type: 'relative_pointer', dx: 5, dy: -2});
  it.input({type: 'button', button: 0, pressed: true}), it.input({type: 'button', button: 0, pressed: false});
  assert.deepEqual(calls.filter(([name]) => name !== 'focus'),
                   [['pointerLocked', 3, true], ['relativePointer', 3, 5, -2], ['button', 3, 0x110, true], ['button', 3, 0x110, false]]);
  it.destroy(3);
  assert.equal(posted.at(-1).lock, 0, 'a window that is gone holds nothing');
  it.clipboard('copied');
  assert.deepEqual(posted.at(-1), {type: 'clipboard', text: 'copied'});
}
{ // An engine that cannot tell the guest is asked for nothing; a paste comes as the keyboard does.
  const it = two(false);
  it.input({type: 'pointer', x: 50, y: 50}), it.input({type: 'button', button: 0, pressed: true}), it.input({type: 'button', button: 0, pressed: false});
  it.pointerLock(1, true), it.cursorShape(1, 0);
  assert.deepEqual(posted, []);
  calls.length = 0;
  it.input({type: 'clipboard', text: 'x'});
  assert.deepEqual(calls, [['clipboard', 'x'], ['focus', 1, true]]);
}
console.log('desktop: what the windows want of the page ok');
