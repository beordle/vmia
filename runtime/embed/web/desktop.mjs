// The desktop of the page (refactor/40-display.md): the windows of the guest's Wayland compositor
// on one screen, in the worker (worker.mjs). It is the `display` vmia.mjs gives each window to: it
// places them, keeps them in order, draws them (screen.mjs) and gives the page's input to the one
// under the pointer, or with the keyboard focus. Coordinates are the guest's logical pixels; the
// canvas has `ratio` device pixels to each.
//
//   const desktop = new Desktop(screen, vmia)   then vmia.screen(...) and run with --gui
//   desktop.input(message)   a message of the page: screen, pointer, button, wheel, key, leave
//   desktop.replaceScreen(screen)   null when the screen was lost (screen.mjs, `lost`): the desktop
//     draws nothing until it gets the next one, which it gives every window's last frame and draws
//
// A window's last frame (its pixels, a copy: the guest's are only valid during `present`, and it
// sends a frame only when the window changed) is the desktop's, kept while the screen can be lost
// (WebGPU, WebGL2): the screen's textures are made from it, again on a new screen. On a screen that
// cannot be lost (2D) none is kept. A frame of the GPU's (presentGpu) is a texture on the guest's
// GPU device, not copied: on a new screen such a window is blank until its client presents again
// (refactor/40-display.md, section 4).

import {evdevKey} from './keys.mjs';

const BTN = [0x110, 0x112, 0x111, 0x113, 0x114]; // a browser's buttons 0..4: left, middle, right, back, forward
const MOD_SHIFT = 1, MOD_LOCK = 2, MOD_CTRL = 4, MOD_ALT = 8, MOD_META = 64; // display_hal.h

export class Desktop {
  #screen;
  #vmia;
  #gl;
  #windows = new Map(); // id -> {id, x, y, width, height, scale, parent, title, shown, state, frame}
  #order = []; // ids, bottom to top
  #width = 800;
  #height = 600;
  #ratio = 1;
  #hover = 0; // the window the pointer is in
  #pointer = {x: 0, y: 0};
  #pressed = 0; // buttons held, and the window that has them
  #grab = 0;
  #drag = null; // {id, dx, dy}: a window the guest asked to move
  #focus = 0;
  #due = false;
  #drawn = 0; // when it last drew
  #next = 0; // where the next window goes
  #onWindowChange = null;

  constructor(screen, vmia, gl = null, onWindowChange = null) {
    this.#screen = screen;
    this.#vmia = vmia;
    this.#gl = gl;
    this.#onWindowChange = onWindowChange;
  }

  get kind() { return this.#screen?.kind ?? null; }

  replaceScreen(screen) {
    this.#screen = screen;
    if (!screen) return;
    for (const window of this.#windows.values()) {
      const frame = window.frame;
      if (!frame) continue;
      screen.upload(window.id, frame.pixels, frame.width, frame.height, frame.width * 4, frame.alpha);
      if (!screen.lost) window.frame = null;
    }
    this.#redraw();
  }

  // The window's frame, kept while the screen can be lost or there is none: one buffer a window,
  // made again only when its size changes.
  #keep(window, pixels, width, height, stride, alpha, damage) {
    if (this.#screen && !this.#screen.lost) {
      window.frame = null;
      return;
    }
    const row = width * 4;
    let frame = window.frame;
    const same = frame && frame.width === width && frame.height === height;
    if (!same) frame = window.frame = {pixels: new Uint8Array(row * height), width, height, alpha};
    frame.alpha = alpha;
    if (same && damage) {
      const {x: dx, y: dy, width: dw, height: dh} = damage;
      const drow = dw * 4;
      for (let y = dy; y < dy + dh; ++y) {
        const srcOff = y * stride + dx * 4;
        frame.pixels.set(pixels.subarray(srcOff, srcOff + drow), y * row + dx * 4);
      }
    } else if (stride === row) {
      frame.pixels.set(pixels.subarray(0, row * height));
    } else {
      for (let y = 0; y < height; ++y) frame.pixels.set(pixels.subarray(y * stride, y * stride + row), y * row);
    }
  }

  // ---- What the guest's compositor shows (vmia.mjs's `display`) -----------------------------------

  create({id, width, height, title, parent, x, y}) {
    const window = {id, x: 0, y: 0, width, height, scale: 1, parent, title, shown: false, state: ''};
    if (parent && this.#windows.has(parent)) {
      const owner = this.#windows.get(parent);
      if (x === 0 && y === 0) {
        window.x = Math.max(0, Math.round(owner.x + (owner.width - width) / 2));
        window.y = Math.max(0, Math.round(owner.y + (owner.height - height) / 2));
      } else {
        window.x = owner.x + x, window.y = owner.y + y;
      }
    } else {
      const step = 32 * (this.#next++ % 8);
      window.x = Math.max(0, Math.min(this.#width - width, 48 + step));
      window.y = Math.max(0, Math.min(this.#height - height, 48 + step));
    }
    this.#windows.set(id, window);
    this.#order.push(id);
    if (!parent || (x === 0 && y === 0)) this.#setFocus(id);
    this.#onWindowChange?.({open: this.#windows.size > 0, count: this.#windows.size, title: window.title || ''});
    return true;
  }

  destroy(id) {
    this.#windows.delete(id);
    this.#order = this.#order.filter(other => other !== id);
    this.#screen?.remove(id);
    if (this.#hover === id) this.#hover = 0;
    if (this.#grab === id) this.#grab = 0, this.#pressed = 0;
    if (this.#drag?.id === id) this.#drag = null;
    if (this.#focus === id) {
      this.#focus = 0;
      const top = [...this.#order].reverse().find(other => !this.#windows.get(other).parent);
      if (top) this.#setFocus(top);
    }
    this.#redraw();
    const topWin = this.#focus ? this.#windows.get(this.#focus) : null;
    this.#onWindowChange?.({open: this.#windows.size > 0, count: this.#windows.size, title: topWin?.title || ''});
  }

  title(id, text) {
    const window = this.#windows.get(id);
    if (window) {
      window.title = text;
      this.#onWindowChange?.({open: this.#windows.size > 0, count: this.#windows.size, title: text || ''});
    }
  }

  resize(id, width, height) {
    const window = this.#windows.get(id);
    if (window) window.width = width, window.height = height, this.#redraw();
  }

  move(id, x, y) { // a popup's place on its parent
    const window = this.#windows.get(id);
    const owner = window && this.#windows.get(window.parent);
    if (owner) window.x = owner.x + x, window.y = owner.y + y, this.#redraw();
  }

  request(id, what, argument) {
    const window = this.#windows.get(id);
    if (!window) return;
    switch (what) {
    case 'move':
      if (this.#pressed) this.#drag = {id, dx: this.#pointer.x - window.x, dy: this.#pointer.y - window.y};
      break;
    case 'maximize':
    case 'fullscreen':
      window.state = argument ? what : '';
      if (argument) {
        window.restore = {x: window.x, y: window.y, width: window.width, height: window.height};
        window.x = 0, window.y = 0;
        if (what === 'maximize') this.#vmia.configure(id, this.#width, this.#height, true, false);
      } else if (window.restore) {
        window.x = window.restore.x, window.y = window.restore.y;
        this.#vmia.configure(id, window.restore.width, window.restore.height, false, false);
      }
      this.#redraw();
      break;
    case 'minimize': // no task bar to bring it back from: it stays
      break;
    }
  }

  clipboard() {}

  imeCursor(id, rect) {
    const window = this.#windows.get(id);
    if (!window || !rect) return null;
    return {
      x: window.x + (rect.x || 0),
      y: window.y + (rect.y || 0),
      width: Math.max(1, rect.width || 2),
      height: Math.max(12, rect.height || 20),
    };
  }

  policy(id, limits) {
    const window = this.#windows.get(id);
    if (!window || !limits) return;
    window.minWidth = Math.max(0, limits.minWidth || 0);
    window.minHeight = Math.max(0, limits.minHeight || 0);
    window.maxWidth = Math.max(0, limits.maxWidth || 0);
    window.maxHeight = Math.max(0, limits.maxHeight || 0);
  }

  present(id, pixels, {width, height, stride, scale, alpha, damage = null}) {
    const window = this.#windows.get(id);
    if (!window) return;
    this.#keep(window, pixels, width, height, stride, alpha, damage);
    this.#screen?.upload(id, pixels, width, height, stride, alpha, damage);
    window.scale = scale || 1;
    window.width = width / window.scale, window.height = height / window.scale;
    window.shown = true;
    this.#redraw();
  }

  presentGpu(id, resource, {width, height, scale, alpha}) {
    const window = this.#windows.get(id);
    if (!window) return;
    if (window.parent) window.isGpuSubsurface = true;
    const texture = this.#gl?.getExportedTexture?.(resource);
    if (texture && this.#screen?.presentGpuTexture) {
      window.frame = null; // the texture is the frame
      this.#screen.presentGpuTexture(id, texture, width, height, alpha);
    } else if (this.#gl?.readExportedPixels) {
      const pixels = this.#gl.readExportedPixels(resource, width, height);
      if (!pixels) return;
      this.#keep(window, pixels, width, height, width * 4, alpha);
      this.#screen?.upload(id, pixels, width, height, width * 4, alpha);
    } else {
      return;
    }
    window.scale = scale || 1;
    window.width = width / window.scale, window.height = height / window.scale;
    window.shown = true;
    this.#redraw();
  }

  // ---- The page's input ---------------------------------------------------------------------------

  input(message) {
    switch (message.type) {
    case 'screen': {
      this.#width = message.width, this.#height = message.height, this.#ratio = message.ratio || 1;
      for (const window of this.#windows.values()) {
        if (window.state === 'maximize') this.#vmia.configure(window.id, this.#width, this.#height, true, false);
      }
      this.#redraw();
      break;
    }
    case 'pointer': this.#motion(message.x, message.y); break;
    case 'relative_pointer': {
      const target = this.#grab || this.#focus || this.#hover;
      if (target && typeof this.#vmia.relativePointer === 'function')
        this.#vmia.relativePointer(target, message.dx || 0, message.dy || 0);
      break;
    }
    case 'leave':
      if (this.#hover && !this.#pressed) this.#vmia.leave(this.#hover), this.#hover = 0;
      break;
    case 'button': this.#button(message.button, message.pressed); break;
    case 'wheel': {
      const target = this.#grab || this.#hover || this.#focus;
      if (!target) break;
      if (message.precise && typeof this.#vmia.scrollPrecise === 'function') {
        this.#vmia.scrollPrecise(target, message.dx || 0, message.dy || 0, message.phase || 0, message.momentum || 0, true);
      } else {
        if (message.dy) this.#vmia.axis(target, 0, message.dy);
        if (message.dx) this.#vmia.axis(target, 1, message.dx);
      }
      break;
    }
    case 'gesture': {
      const target = this.#grab || this.#hover || this.#focus;
      if (!target || typeof this.#vmia.gesture !== 'function') break;
      this.#vmia.gesture(target, message.kind || 1, message.value || 0, message.mask || 0, message.phase || 2);
      break;
    }
    case 'key': {
      const code = evdevKey(message.code);
      if (code === undefined || !this.#focus) break;
      const modifiers = (message.shift ? MOD_SHIFT : 0) | (message.ctrl ? MOD_CTRL : 0) | (message.alt ? MOD_ALT : 0) |
                        (message.meta ? MOD_META : 0);
      this.#vmia.key(this.#focus, code, message.pressed, modifiers, message.capsLock ? MOD_LOCK : 0);
      break;
    }
    case 'ime_preedit':
      if (this.#focus && typeof this.#vmia.imePreedit === 'function') {
        const text = String(message.text || '');
        const len = new TextEncoder().encode(text).length;
        this.#vmia.imePreedit(this.#focus, text, message.cursorBegin ?? len, message.cursorEnd ?? len);
      }
      break;
    case 'ime_commit':
      if (this.#focus && typeof this.#vmia.imeCommit === 'function') {
        const text = String(message.text || '');
        if (text) this.#vmia.imeCommit(this.#focus, text);
      }
      break;
    }
  }

  // The screen's size the guest is told of, for vmia.screen before it runs.
  get size() { return {width: this.#width, height: this.#height}; }

  #motion(x, y) {
    this.#pointer = {x, y};
    if (this.#drag) {
      const window = this.#windows.get(this.#drag.id);
      if (window) {
        window.x = x - this.#drag.dx, window.y = y - this.#drag.dy;
        this.#follow(window);
        this.#redraw();
      }
      return;
    }
    const target = this.#grab || this.#under(x, y);
    if (target !== this.#hover && !this.#grab) {
      if (this.#hover) this.#vmia.leave(this.#hover);
      this.#hover = target;
    }
    if (target) {
      const window = this.#windows.get(target);
      this.#vmia.pointer(target, x - window.x, y - window.y);
    }
  }

  #button(button, pressed) {
    const code = BTN[button];
    if (code === undefined) return;
    if (pressed) {
      if (!this.#pressed) this.#grab = this.#under(this.#pointer.x, this.#pointer.y);
      this.#pressed |= 1 << button;
      if (this.#grab) {
        this.#raise(this.#grab);
        if (this.#grab !== this.#hover) {
          if (this.#hover) this.#vmia.leave(this.#hover);
          this.#hover = this.#grab;
          const w = this.#windows.get(this.#grab);
          if (w) this.#vmia.pointer(this.#grab, this.#pointer.x - w.x, this.#pointer.y - w.y);
        }
      }
    } else {
      this.#pressed &= ~(1 << button);
    }
    const target = this.#grab;
    if (target) this.#vmia.button(target, code, pressed);
    if (!this.#pressed) {
      this.#grab = 0;
      this.#drag = null;
      this.#motion(this.#pointer.x, this.#pointer.y); // the window under the pointer now
    }
  }

  // The topmost shown interactive window at (x, y), or 0 (GPU subsurfaces pass input through to their parent).
  #under(x, y) {
    for (let index = this.#order.length - 1; index >= 0; --index) {
      const window = this.#windows.get(this.#order[index]);
      if (window.shown && !window.isGpuSubsurface && x >= window.x && y >= window.y && x < window.x + window.width && y < window.y + window.height)
        return window.id;
    }
    return 0;
  }

  // A toplevel to the top with its popups/child dialogs, keeping modal children on top and focused.
  #raise(id) {
    let top = id;
    while (this.#windows.get(top)?.parent) top = this.#windows.get(top).parent;
    const family = new Set([top]);
    for (const window of this.#windows.values()) if (this.#ownedBy(window, top)) family.add(window.id);
    const familyOrder = this.#order.filter(other => family.has(other));
    this.#order = [...this.#order.filter(other => !family.has(other)), ...familyOrder];
    const focusable = familyOrder.filter(other => !this.#windows.get(other)?.isGpuSubsurface);
    const focusTarget = focusable.length ? focusable[focusable.length - 1] : top;
    this.#setFocus(focusTarget);
    this.#redraw();
  }

  #ownedBy(window, top) {
    for (let parent = window.parent; parent; parent = this.#windows.get(parent)?.parent) if (parent === top) return true;
    return false;
  }

  // A moved window's popups go with it.
  #follow(window) {
    for (const other of this.#windows.values()) {
      if (other.parent !== window.id) continue;
      other.x += window.x - (window.lastX ?? window.x);
      other.y += window.y - (window.lastY ?? window.y);
    }
    window.lastX = window.x, window.lastY = window.y;
  }

  #setFocus(id) {
    if (this.#focus === id) return;
    if (this.#focus) this.#vmia.focus(this.#focus, false);
    this.#focus = id;
    if (id) this.#vmia.focus(id, true);
  }

  // Draws soon, once however many frames came, at most every 16 ms.
  #redraw() {
    if (this.#due) return;
    this.#due = true;
    const draw = () => {
      this.#due = false;
      if (!this.#screen) return; // replaceScreen draws again
      const ratio = this.#ratio;
      const windows = [];
      for (const id of this.#order) {
        const window = this.#windows.get(id);
        if (!window.shown) continue;
        windows.push({id, x: Math.round(window.x * ratio), y: Math.round(window.y * ratio),
                      width: Math.round(window.width * ratio), height: Math.round(window.height * ratio)});
      }
      this.#screen.draw(windows, Math.round(this.#width * ratio), Math.round(this.#height * ratio));
    };
    // A timer, not requestAnimationFrame: in a worker that the guest keeps busy (vmia.mjs runs it
    // in turns of the event loop, back to back), Chromium gives a worker's animation frames once.
    const wait = Math.max(0, this.#drawn + 16 - performance.now());
    const run = () => {
      this.#drawn = performance.now();
      draw();
    };
    if (wait === 0) queueMicrotask(run);
    else setTimeout(run, wait);
  }
}
