// The desktop's layout (runtime/embed/web/desktop.mjs) without a page or a guest: how large the guest's
// screen is, and that a window larger than the page is seen and clicked whole (refactor/40-display.md).
//
//   node tests/web/desktop_unit.mjs
import assert from 'node:assert/strict';
import {Desktop} from '../../runtime/embed/web/desktop.mjs';

globalThis.postMessage = () => {};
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
