// The desktop of the page (refactor/40-display.md): the windows of the guest's Wayland compositor
// on one screen, in the worker (worker.mjs). It is the `display` vmia.mjs gives each window to: it
// places them, keeps them in order, draws them (screen.mjs) and gives the page's input to the one
// under the pointer, or with the keyboard focus. Coordinates are the guest's logical pixels; the
// canvas has `ratio` device pixels to each.
//
//   const desktop = new Desktop(screen, vmia)   then vmia.screen(...) and run with --gui
//   desktop.input(message)   a message of the page: screen, pointer, button, wheel, key, leave, touch
//     (a finger of a touchscreen, {id, phase: 'down'|'move'|'up'|'cancel', x, y}: it goes to the window
//     it went down on, as a finger; the guest's side makes the first one the pointer of a window that
//     takes no fingers, display/gui.c)
//     A `screen` message with `zoom` is the page of one program (app.mjs): its window fills the screen
//     (#layout), and the coordinates of the page's input are the screen's, which this turns into the guest's
//     What the windows want of the page comes back in one message, posted when it changed (#tell):
//     {type: 'seat', text, lock, cursor}, which input.mjs describes; its answers are ime_preedit, ime_commit and
//     pointer_locked, each with the window's id it was told. {type: 'clipboard', text | png} goes both ways.
//   desktop.size   the size of the guest's screen, for vmia.screen: the page's, but SCREEN_LEAST at least
//   desktop.frames   how many frames the guest has shown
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
const ZOOM_MOST = 4; // a small dialog alone is not made a wall of pixels
const BLACK = [0, 0, 0];
// wp_cursor_shape_device_v1.shape is CSS's list of cursors, from 1; 0: the program hides it, and draws its own or none.
const CURSORS = ['none', 'default', 'context-menu', 'help', 'pointer', 'progress', 'wait', 'cell', 'crosshair', 'text',
  'vertical-text', 'alias', 'copy', 'move', 'no-drop', 'not-allowed', 'grab', 'grabbing', 'e-resize', 'n-resize', 'ne-resize',
  'nw-resize', 's-resize', 'se-resize', 'sw-resize', 'w-resize', 'ew-resize', 'ns-resize', 'nesw-resize', 'nwse-resize',
  'col-resize', 'row-resize', 'all-scroll', 'zoom-in', 'zoom-out'];
// A monitor is no smaller, whatever the page is: a program that asks for the mode every monitor has
// (a full screen of 1280x720) finds none on a smaller one, and ends.
const SCREEN_LEAST = {width: 1280, height: 720};
const MOD_SHIFT = 1, MOD_LOCK = 2, MOD_CTRL = 4, MOD_ALT = 8, MOD_META = 64; // display_hal.h

// Whether the guest says that a window has one size only (xdg_toplevel's least size is its greatest):
// such a one is shown as it is, never made to fill the screen, which its program does not expect.
const fixedSize = window => window.minWidth > 0 && window.minWidth === window.maxWidth &&
  window.minHeight > 0 && window.minHeight === window.maxHeight;

const area = window => window.width * window.height;

export class Desktop {
  #screen;
  #vmia;
  #gl;
  #windows = new Map(); // id -> {id, x, y, width, height, scale, parent, title, shown, state, frame}
  #order = []; // ids, bottom to top
  #width = 800;
  #height = 600;
  #ratio = 1;
  #zoom = false; // the screen message's `zoom`
  #frames = 0;
  #hover = 0; // the window the pointer is in
  #pointer = {x: 0, y: 0};
  #keys = new Set(); // the keys held (evdev codes)
  #pressed = 0; // buttons held, and the window that has them
  #grab = 0;
  #drag = null; // {id, dx, dy}: a window the guest asked to move
  #focus = 0;
  #touches = new Map(); // a finger's id -> the window it went down on
  #firstTouch = null; // the finger down first while none was: it raises a window, and drags one
  #due = false;
  #drawn = 0; // when it last drew
  #next = 0; // where the next window goes
  #onWindowChange = null;
  #seat = null; // what #tell told the page last
  #told = '';
  #locked = 0; // the window that has the pointer for itself

  constructor(screen, vmia, gl = null, onWindowChange = null) {
    this.#screen = screen;
    this.#vmia = vmia;
    this.#gl = gl;
    this.#onWindowChange = onWindowChange;
  }

  get kind() { return this.#screen?.kind ?? null; }
  get frames() { return this.#frames; }

  // Where the guest's coordinates are on the screen: (x, y) of the guest's at (left, top), `scale` to
  // one. Without `zoom` they are the same, unless a window is larger than the page: then all of it is
  // shown smaller, so that the window has room. With `zoom`, the largest window as large as the screen lets it
  // be, in its middle. A window that has one size (a game's) and holds a picture of the GPU's that is
  // most of it is only that picture's frame: the picture fills the screen, and `frame` is not drawn.
  #layout() {
    const main = this.#zoom ? this.#main() : null;
    if (!main) {
      let width = this.#width, height = this.#height;
      for (const window of this.#windows.values())
        if (window.shown && !window.parent) width = Math.max(width, window.width), height = Math.max(height, window.height);
      return {x: 0, y: 0, scale: Math.min(this.#width / width, this.#height / height), left: 0, top: 0, frame: 0};
    }
    let picture = main;
    if (fixedSize(main)) {
      for (const window of this.#windows.values()) {
        if (window.shown && window.isGpuSubsurface && window.parent === main.id && area(window) * 4 >= area(main) * 3)
          picture = window;
      }
    }
    const scale = Math.min(this.#width / picture.width, this.#height / picture.height, ZOOM_MOST);
    return {x: picture.x, y: picture.y, scale, frame: picture === main ? 0 : main.id,
            left: (this.#width - picture.width * scale) / 2, top: (this.#height - picture.height * scale) / 2};
  }

  #main() {
    let main = null;
    for (const window of this.#windows.values())
      if (window.shown && !window.parent && area(window) > (main ? area(main) : 0)) main = window;
    return main;
  }

  #toGuest({x, y}) {
    const at = this.#layout();
    return {x: at.x + (x - at.left) / at.scale, y: at.y + (y - at.top) / at.scale};
  }

  #toScreen({x, y}) {
    const at = this.#layout();
    return {x: at.left + (x - at.x) * at.scale, y: at.top + (y - at.y) * at.scale};
  }

  // Where a dialog goes: the middle of the program's window where that is all there is to see, else
  // the screen's; whole, so that its title bar can be reached.
  #middle(width, height) {
    const around = (this.#zoom && this.#main()) || {x: 0, y: 0, width: this.#width, height: this.#height};
    return {x: Math.max(0, Math.round(around.x + (around.width - width) / 2)),
            y: Math.max(0, Math.round(around.y + (around.height - height) / 2))};
  }

  replaceScreen(screen) {
    this.#screen = screen;
    if (!screen) return;
    for (const window of this.#windows.values()) {
      if (window.gpuFrame && screen.presentGpuTexture) {
        const gf = window.gpuFrame;
        const tex = this.#gl?.getExportedTexture?.(gf.resource);
        if (tex) {
          const flipY = Boolean(this.#gl?.isYFlipped?.(gf.resource));
          screen.presentGpuTexture(window.id, tex, gf.width, gf.height, gf.alpha, flipY);
        }
        continue;
      }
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
      if (dx === 0 && dw === width && stride === row) {
        frame.pixels.set(pixels.subarray(dy * stride, (dy + dh) * stride), dy * row);
      } else {
        const drow = dw * 4;
        for (let y = dy; y < dy + dh; ++y) {
          const srcOff = y * stride + dx * 4;
          frame.pixels.set(pixels.subarray(srcOff, srcOff + drow), y * row + dx * 4);
        }
      }
    } else if (stride === row) {
      frame.pixels.set(pixels.subarray(0, row * height));
    } else {
      for (let y = 0; y < height; ++y) frame.pixels.set(pixels.subarray(y * stride, y * stride + row), y * row);
    }
  }

  // ---- What the guest's compositor shows (vmia.mjs's `display`) -----------------------------------

  create({id, width, height, title, parent, x, y, limits}) {
    const window = {id, x: 0, y: 0, width, height, scale: 1, parent, title, shown: false, state: ''};
    this.#limit(window, limits);
    if (parent && this.#windows.has(parent)) {
      const owner = this.#windows.get(parent);
      if (x === 0 && y === 0) {
        window.x = Math.max(0, Math.round(owner.x + (owner.width - width) / 2));
        window.y = Math.max(0, Math.round(owner.y + (owner.height - height) / 2));
      } else {
        window.x = owner.x + x, window.y = owner.y + y;
      }
    } else if (!fixedSize(window) && ((width >= this.#width - 8 && height >= this.#height - 8) ||
               (width >= 600 && height >= 400 && (width >= this.#width * 0.75 || height >= this.#height * 0.75)))) {
      window.x = 0;
      window.y = 0;
      window.state = 'maximize';
      if (width !== this.#width || height !== this.#height) {
        this.#vmia.configure(id, this.#width, this.#height, true, false);
      }
    } else if (this.#windows.size > 0) {
      // Center secondary toplevel dialogs/splash windows in the viewport so their titlebar is never clipped.
      Object.assign(window, this.#middle(width, height));
    } else {
      const step = 32 * (this.#next++ % 8);
      window.x = Math.max(0, Math.min(this.#width - width, 48 + step));
      window.y = Math.max(0, Math.min(this.#height - height, 48 + step));
    }
    this.#windows.set(id, window);
    const hasMaximized = !parent && [...this.#windows.values()].some(
      w => w.id !== id && (w.state === 'maximize' || w.state === 'fullscreen'));
    if (hasMaximized) {
      this.#order.unshift(id);
    } else {
      this.#order.push(id);
      if (!parent || (x === 0 && y === 0)) this.#setFocus(id);
    }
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
    if (this.#locked === id) this.#locked = 0;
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
    if (window) this.#sized(window, width, height), this.#redraw();
  }

  // A window's size, and where it is when it grew past the screen's edge: where all of it is seen.
  #sized(window, width, height) {
    const grew = width > window.width || height > window.height;
    window.width = width, window.height = height;
    if (!grew || window.parent || this.#zoom) return;
    const {scale} = this.#layout();
    window.lastX = window.x, window.lastY = window.y;
    window.x = Math.max(0, Math.min(window.x, this.#width / scale - width));
    window.y = Math.max(0, Math.min(window.y, this.#height / scale - height));
    this.#follow(window);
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
      if (this.#pressed || this.#firstTouch !== null)
        this.#drag = {id, dx: this.#pointer.x - window.x, dy: this.#pointer.y - window.y};
      break;
    case 'maximize':
    case 'fullscreen':
      window.state = argument ? what : '';
      if (argument) {
        window.restore = {x: window.x, y: window.y, width: window.width, height: window.height};
        window.x = 0, window.y = 0;
        if (what === 'maximize') this.#vmia.configure(id, this.#width, this.#height, true, false);
        this.#raise(id);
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

  clipboard(text) { postMessage({type: 'clipboard', text}); }
  clipboardPng(png) { postMessage({type: 'clipboard', png}); }

  // What a window wants: text from an input method, and where its caret is; the pointer for itself; a cursor.
  textInput(id, {enabled, purpose}) { this.#want(id, {text: enabled ? {purpose} : null, caret: null}); }
  imeCursor(id, rect) { this.#want(id, {caret: rect.x || rect.y || rect.width || rect.height ? rect : null}); }
  pointerLock(id, locked) { this.#want(id, {lock: locked}); }
  cursorShape(id, shape) { this.#want(id, {cursor: CURSORS[shape] ?? 'default'}); }

  #want(id, wish) {
    const window = this.#windows.get(id);
    if (!window) return;
    Object.assign(window, wish);
    this.#tell();
  }

  // What the page is to do: what the window with the keyboard wants, or one of the same program window's (a
  // toolkit may ask for a part of it), and the cursor of the one under the pointer. An engine that cannot tell
  // the guest (vmia.mjs, hostInput) is asked for nothing.
  #tell() {
    if (!this.#vmia.hostInput) return;
    const top = id => {
      while (this.#windows.get(id)?.parent) id = this.#windows.get(id).parent;
      return id;
    };
    const focus = this.#windows.get(this.#focus), family = top(this.#focus);
    const one = wants => (focus && wants(focus) ? focus : focus && [...this.#windows.values()].find(other => wants(other) && top(other.id) === family));
    const typed = one(window => window.text), caret = typed?.caret;
    let text = null;
    if (typed) {
      const {scale} = this.#layout();
      const place = caret ? this.#toScreen({x: typed.x + caret.x, y: typed.y + caret.y}) : {x: 0, y: 0};
      text = {id: typed.id, x: Math.round(place.x), y: Math.round(place.y), width: Math.round((caret?.width ?? 0) * scale),
              height: Math.round((caret?.height ?? 0) * scale), caret: Boolean(caret), purpose: typed.text.purpose};
    }
    const seat = {text, lock: one(window => window.lock)?.id ?? 0, cursor: this.#windows.get(this.#hover)?.cursor ?? 'default'};
    const told = JSON.stringify(seat);
    if (told === this.#told) return;
    this.#told = told;
    this.#seat = seat;
    postMessage({type: 'seat', ...seat});
  }

  #wvOriginX = null;
  #wvOriginY = null;
  #wvObscured = false;

  #syncWebviewOrigin() {
    let topIdx = -1;
    let top = null;
    for (let i = this.#order.length - 1; i >= 0; --i) {
      const w = this.#windows.get(this.#order[i]);
      if (w && w.shown && !w.parent) { top = w; topIdx = i; break; }
    }
    if (!top) return;
    const origin = this.#toScreen(top); // its place: an <iframe> is not made larger with the window
    const ox = Math.round(origin.x || 0), oy = Math.round(origin.y || 0);
    if (ox !== this.#wvOriginX || oy !== this.#wvOriginY) {
      this.#wvOriginX = ox;
      this.#wvOriginY = oy;
      postMessage({type: 'webview_cmd', json: JSON.stringify({op: 'origin', x: ox, y: oy})});
    }
    // Hide native <iframe> overlays whenever a dialog, popup, or dropdown menu is stacked above
    // the main toplevel window so modal dialogs are never hidden behind z-index:2 iframes.
    let obscured = false;
    for (let i = topIdx + 1; i < this.#order.length; ++i) {
      const w = this.#windows.get(this.#order[i]);
      if (w && w.shown && !w.isGpuSubsurface) { obscured = true; break; }
    }
    // Also hide if a second separate toplevel dialog is shown above the primary window.
    if (!obscured && this.#windows.size > 1) {
      for (let i = 0; i < topIdx; ++i) {
        const w = this.#windows.get(this.#order[i]);
        if (w && w.shown && !w.parent && w.width >= 600 && w.height >= 400) {
          // `top` itself is a smaller dialog/popup above the main app window.
          if (top.width < w.width || top.height < w.height) { obscured = true; break; }
        }
      }
    }
    if (obscured !== this.#wvObscured) {
      this.#wvObscured = obscured;
      postMessage({type: 'webview_cmd', json: JSON.stringify({op: 'obscured', obscured: obscured ? 1 : 0})});
    }
  }

  webviewCmd(json) {
    this.#syncWebviewOrigin();
    postMessage({type: 'webview_cmd', json});
  }

  policy(id, limits) {
    this.#limit(this.#windows.get(id), limits);
  }

  #limit(window, limits) {
    if (!window || !limits) return;
    window.minWidth = Math.max(0, limits.minWidth || 0);
    window.minHeight = Math.max(0, limits.minHeight || 0);
    window.maxWidth = Math.max(0, limits.maxWidth || 0);
    window.maxHeight = Math.max(0, limits.maxHeight || 0);
  }

  present(id, pixels, {width, height, stride, scale, alpha, damage = null}) {
    const window = this.#windows.get(id);
    if (!window) return;
    ++this.#frames;
    this.#keep(window, pixels, width, height, stride, alpha, damage);
    this.#screen?.upload(id, pixels, width, height, stride, alpha, damage);
    window.scale = scale || 1;
    window.shown = true;
    this.#sized(window, width / window.scale, height / window.scale);
    this.#redraw();
  }

  presentGpu(id, resource, {width, height, scale, alpha}) {
    const window = this.#windows.get(id);
    if (!window) return;
    ++this.#frames;
    if (window.parent) window.isGpuSubsurface = true;
    window.gpuFrame = {resource, width, height, scale: scale || 1, alpha};
    const texture = this.#gl?.getExportedTexture?.(resource);
    if (texture && this.#screen?.presentGpuTexture) {
      window.frame = null; // the texture is the frame
      const flipY = Boolean(this.#gl?.isYFlipped?.(resource));
      this.#screen.presentGpuTexture(id, texture, width, height, alpha, flipY);
    } else if (this.#screen?.presentGpuCanvas && this.#gl?.blitExportedToCanvas) {
      const srcCanvas = this.#gl.blitExportedToCanvas(resource, width, height);
      if (!srcCanvas) return;
      window.frame = null;
      this.#screen.presentGpuCanvas(id, srcCanvas, width, height, alpha);
    } else if (this.#gl?.readExportedPixels) {
      const pixels = this.#gl.readExportedPixels(resource, width, height);
      if (!pixels) return;
      this.#keep(window, pixels, width, height, width * 4, alpha);
      this.#screen?.upload(id, pixels, width, height, width * 4, alpha);
    } else if (!this.#screen) {
      // Screen not attached yet (e.g. during snapshot restore): gpuFrame is saved for replaceScreen().
      window.frame = null;
    } else {
      return;
    }
    window.scale = scale || 1;
    window.shown = true;
    this.#sized(window, width / window.scale, height / window.scale);
    this.#redraw();
  }

  // ---- The page's input ---------------------------------------------------------------------------

  input(message) {
    switch (message.type) {
    case 'screen': {
      this.#width = message.width, this.#height = message.height, this.#ratio = message.ratio || 1;
      this.#zoom = Boolean(message.zoom);
      for (const window of this.#windows.values()) {
        if (window.parent) continue;
        if (window.state === 'maximize' ||
            (window.shown && !fixedSize(window) && window.width >= 600 && window.height >= 400)) {
          window.x = 0;
          window.y = 0;
          window.state = 'maximize';
          this.#vmia.configure(window.id, this.#width, this.#height, true, false);
        } else {
          window.x = Math.max(0, Math.min(window.x, Math.max(0, this.#width - window.width)));
          window.y = Math.max(0, Math.min(window.y, Math.max(0, this.#height - window.height)));
        }
      }
      this.#redraw();
      break;
    }
    case 'pointer': {
      const {x, y} = this.#toGuest(message);
      this.#motion(x, y);
      break;
    }
    case 'relative_pointer': {
      const {scale} = this.#layout();
      if (this.#locked) this.#vmia.relativePointer(this.#locked, message.dx / scale, message.dy / scale);
      break;
    }
    case 'pointer_locked':
      if (!this.#windows.has(message.id)) break;
      this.#locked = message.held ? message.id : 0;
      this.#vmia.pointerLocked(message.id, message.held);
      break;
    case 'leave':
      if (this.#hover && !this.#pressed) this.#vmia.leave(this.#hover), this.#hover = 0;
      break;
    case 'button': this.#button(message.button, message.pressed); break;
    case 'touch': {
      const {x, y} = this.#toGuest(message);
      this.#touch(message.id, message.phase, x, y);
      break;
    }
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
      if (message.pressed) this.#keys.add(code);
      else this.#keys.delete(code);
      const modifiers = (message.shift ? MOD_SHIFT : 0) | (message.ctrl ? MOD_CTRL : 0) | (message.alt ? MOD_ALT : 0) |
                        (message.meta ? MOD_META : 0);
      this.#vmia.key(this.#focus, code, message.pressed, modifiers, message.capsLock ? MOD_LOCK : 0);
      break;
    }
    case 'keys_up':
      for (const code of this.#keys) if (this.#focus) this.#vmia.key(this.#focus, code, false, 0, 0);
      this.#keys.clear();
      break;
    case 'ime_preedit':
      if (message.id === this.#seat?.text?.id) {
        const end = new TextEncoder().encode(message.text).length;
        this.#vmia.imePreedit(message.id, message.text, end, end);
      }
      break;
    case 'ime_commit': // not into the window that the keyboard went to meanwhile
      if (message.id === this.#seat?.text?.id) this.#vmia.imeCommit(message.id, message.text);
      break;
    case 'clipboard':
      if (message.png) this.#vmia.clipboardPng(message.png);
      else this.#vmia.clipboard(message.text);
      // An older engine offers it to a window only when the keyboard comes to it.
      if (!this.#vmia.hostInput && this.#focus) this.#vmia.focus(this.#focus, true);
      break;
    case 'drop_files': {
      const {x, y} = this.#toGuest({x: Number(message.x) || 0, y: Number(message.y) || 0});
      const target = this.#under(x, y) || this.#focus || this.#hover;
      const uriList = String(message.uriList || '');
      if (target && uriList && typeof this.#vmia.dropFiles === 'function') {
        const win = this.#windows.get(target);
        const wx = win ? Math.max(0, x - win.x) : x;
        const wy = win ? Math.max(0, y - win.y) : y;
        this.#vmia.dropFiles(target, wx, wy, uriList);
      }
      break;
    }
    }
  }

  get size() {
    return {width: Math.max(this.#width, SCREEN_LEAST.width), height: Math.max(this.#height, SCREEN_LEAST.height)};
  }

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
      this.#tell();
    }
    if (target) {
      const window = this.#windows.get(target);
      this.#vmia.pointer(target, x - window.x, y - window.y);
    }
  }

  #touch(id, phase, x, y) {
    if (phase === 'down') {
      const target = this.#under(x, y);
      if (!target) return;
      this.#touches.set(id, target);
      if (this.#firstTouch === null) this.#firstTouch = id, this.#pointer = {x, y}, this.#raise(target);
    }
    const target = this.#touches.get(id);
    if (!target) return;
    const first = id === this.#firstTouch, ends = phase === 'up' || phase === 'cancel';
    if (first) this.#pointer = {x, y};
    if (first && this.#drag && !ends) {
      const window = this.#windows.get(this.#drag.id);
      if (window) window.x = x - this.#drag.dx, window.y = y - this.#drag.dy, this.#follow(window), this.#redraw();
    } else {
      const window = this.#windows.get(target);
      if (window) this.#vmia.touch(target, id, phase, x - window.x, y - window.y);
    }
    if (!ends) return;
    this.#touches.delete(id);
    if (first) this.#firstTouch = null, this.#drag = null;
  }

  #button(button, pressed) {
    const code = BTN[button];
    if (code === undefined) return;
    if (this.#locked) { // the pointer is nowhere but in that window
      this.#pressed = pressed ? this.#pressed | 1 << button : this.#pressed & ~(1 << button);
      if (!this.#pressed) this.#grab = 0;
      return this.#vmia.button(this.#locked, code, pressed);
    }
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
    this.#tell();
  }

  // Draws soon, once however many frames came, at most every 16 ms.
  #redraw() {
    this.#syncWebviewOrigin();
    if (this.#due) return;
    this.#due = true;
    const draw = () => {
      this.#due = false;
      if (!this.#screen) return; // replaceScreen draws again
      const ratio = this.#ratio, at = this.#layout();
      const windows = [];
      for (const id of this.#order) {
        const window = this.#windows.get(id);
        if (!window.shown || id === at.frame) continue;
        const {x, y} = this.#toScreen(window);
        windows.push({id, x: Math.round(x * ratio), y: Math.round(y * ratio),
                      width: Math.round(window.width * at.scale * ratio), height: Math.round(window.height * at.scale * ratio)});
      }
      this.#screen.draw(windows, Math.round(this.#width * ratio), Math.round(this.#height * ratio),
                        this.#zoom ? BLACK : undefined);
    };
    // A timer, not requestAnimationFrame: in a worker that the guest keeps busy (vmia.mjs runs it
    // in turns of the event loop, back to back), Chromium gives a worker's animation frames once.
    const wait = Math.max(0, this.#drawn + 16 - performance.now());
    const run = () => {
      this.#drawn = performance.now();
      this.#tell(); // a caret moves with its window
      draw();
    };
    if (wait === 0) queueMicrotask(run);
    else setTimeout(run, wait);
  }
}
