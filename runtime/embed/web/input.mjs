// What a person does on the desktop (#screen), as messages for desktop.mjs: the mouse, fingers, keys,
// the input method, the clipboard, and the pointer that a program holds (refactor/40-display.md, 4.2).
//
//   const input = new PageInput(element, post)   element is #screen, post(message) sends to the worker
//   input.seat(message)        what the window with the keyboard wants now (desktop.mjs, `seat`):
//     text    {id, x, y, width, height, caret, purpose}: it takes text (text-input-v3), at this place on the
//             element; caret: it said where. null: it takes none
//     lock    the window that wants the pointer for itself, or 0
//     cursor  a CSS cursor
//   input.clipboard({text} | {png})   a program in the guest copied this
//   input.method = 'auto' | 'on' | 'off'   the input method, which is for whoever plays to say last
//
// An input method works only on something that can be edited: the text field here, unseen, at the place
// the program said its caret is. The keyboard focus is either its (the input method is on) or the
// element's (off: every key is a key, by its place on the keyboard). 'auto' turns it on for a window
// that takes text and said where its caret is: many toolkits say of every window that it takes text, a game
// too, whose letter keys an input method would take away.

import {usCharacter} from './keys.mjs';

const PASSWORD = 8, PIN = 9; // zwp_text_input_v3.content_purpose
const BUTTON_BITS = [1, 4, 2, 8, 16]; // MouseEvent.buttons of a button
const LOCK_SETTLES_MS = 30; // a program that warps its pointer locks it and lets go at once
const TYPED_WITHIN_MS = 60, PASTED_WITHIN_MS = 200; // how long a key waits for what the browser makes of it
// The chords a Mac makes with Command and every other system with Ctrl, as on macOS's own display (display_cocoa.m).
const COMMANDS = new Set(['KeyA', 'KeyC', 'KeyF', 'KeyS', 'KeyV', 'KeyX', 'KeyY', 'KeyZ']);

export class PageInput {
  #element;
  #post;
  #mac;
  #field;
  #method = 'auto';
  #seat = {text: null, lock: 0, cursor: 'default'};
  #down = new Set(); // the keys the guest has as held, by code
  #waiting = null; // a key that waits for the text or the paste the browser makes of it: {code, go, character}
  #composing = 0; // the window an input method composes for
  #locked = 0; // the window that has the pointer
  #lockTimer = 0;
  #letGo = false; // this page let go of the pointer itself
  #guestText = null; // what the guest copied last, or was given: no news to it
  #unwritten = null; // what the guest copied and the browser did not take yet

  constructor(element, post, {platform = navigator.platform} = {}) {
    this.#element = element;
    this.#post = post;
    this.#mac = /^(Mac|iP)/.test(platform);
    this.#field = this.#makeField();
    element.append(this.#field);
    this.#listen();
  }

  get method() { return this.#method; }
  set method(method) {
    this.#method = method;
    this.#settle();
  }

  seat({text, lock, cursor}) {
    const asked = lock !== this.#seat.lock;
    this.#seat = {text, lock, cursor};
    this.#element.style.cursor = cursor;
    this.#settle();
    clearTimeout(this.#lockTimer);
    if (lock !== this.#locked) this.#lockTimer = setTimeout(() => this.#lock(), LOCK_SETTLES_MS);
    else if (lock && asked) this.#post({type: 'pointer_locked', id: lock, held: true}); // asked again, and never let go
  }

  // ---- The text field, and who has the keyboard -----------------------------------------------------

  #makeField() {
    const field = document.createElement('textarea');
    field.id = 'screenText';
    field.tabIndex = -1;
    field.rows = 1;
    field.spellcheck = false;
    for (const name of ['autocomplete', 'autocorrect', 'autocapitalize']) field.setAttribute(name, 'off');
    field.setAttribute('aria-hidden', 'true');
    Object.assign(field.style, {
      position: 'absolute', left: '0', top: '0', width: '1px', height: '1em', padding: '0', border: '0', margin: '0',
      opacity: '0', resize: 'none', outline: 'none', overflow: 'hidden', whiteSpace: 'pre', pointerEvents: 'none',
    });
    return field;
  }

  get #on() {
    const text = this.#seat.text;
    return Boolean(text) && this.#method !== 'off' && !this.#locked && text.purpose !== PASSWORD && text.purpose !== PIN &&
      (this.#method === 'on' || text.caret);
  }

  #has() { return this.#element.contains(document.activeElement); }

  // The keyboard where it should be, while it is the desktop's; the field where the program's caret is.
  #settle() {
    const text = this.#seat.text;
    if (text) {
      // Without a caret: the bottom of the window, where a list of candidates is in nobody's way.
      const x = text.caret ? text.x : this.#element.clientWidth / 2;
      const y = text.caret ? text.y : this.#element.clientHeight - 24;
      const height = Math.max(12, Math.min(text.caret ? text.height : 20, 64));
      Object.assign(this.#field.style, {left: `${x}px`, top: `${y}px`, height: `${height}px`, fontSize: `${height * 0.8}px`});
    }
    if (this.#has() && !(this.#waiting?.paste)) this.#focus();
  }

  #focus() {
    const to = this.#on ? this.#field : this.#element;
    if (document.activeElement !== to) to.focus({preventScroll: true});
  }

  // ---- Keys ---------------------------------------------------------------------------------------

  #key(event, pressed, {ctrl = event.ctrlKey, meta = event.metaKey} = {}) {
    if (pressed) this.#down.add(event.code);
    else this.#down.delete(event.code);
    this.#post({type: 'key', code: event.code, pressed, shift: event.shiftKey, ctrl, alt: event.altKey, meta,
                capsLock: event.getModifierState('CapsLock')});
  }

  // Pressed and let go of at once: a browser on a Mac tells of no key let go of while Command is held. What is
  // Ctrl elsewhere is Ctrl to the guest.
  #command(event) {
    if (!COMMANDS.has(event.code)) return this.#key(event, true), this.#key(event, false);
    for (const code of ['MetaLeft', 'MetaRight']) if (this.#down.delete(code)) this.#tap(code, false);
    this.#tap('ControlLeft', true, {ctrl: true});
    this.#key(event, true, {ctrl: true, meta: false});
    this.#key(event, false, {ctrl: true, meta: false});
    this.#tap('ControlLeft', false);
  }

  #tap(code, pressed, {ctrl = false} = {}) {
    this.#post({type: 'key', code, pressed, shift: false, ctrl, alt: false, meta: false, capsLock: false});
  }

  // A key that waits, to the guest now, or not at all (the text it made went instead).
  #release(go = true) {
    const waiting = this.#waiting;
    if (!waiting) return;
    this.#waiting = null;
    clearTimeout(waiting.timer);
    if (go) waiting.go();
    if (waiting.paste) this.#settle();
  }

  #wait(waiting, ms) {
    this.#waiting = waiting;
    waiting.timer = setTimeout(() => this.#release(), ms);
  }

  #keydown(event) {
    this.#write();
    if (event.isComposing || event.keyCode === 229 || event.key === 'Process') return; // the input method's
    this.#release();
    const command = this.#mac && event.metaKey && !/^Meta/.test(event.code);
    const go = () => (command ? this.#command(event) : this.#key(event, true));
    const pastes = (event.code === 'KeyV' && !event.altKey && (command || (event.ctrlKey && !event.metaKey))) ||
      (event.code === 'Insert' && event.shiftKey && !event.ctrlKey && !event.altKey);
    if (pastes && !event.repeat) {
      // The browser pastes into the field, and the guest has the text before the key that asks for it.
      this.#wait({paste: true, code: event.code, go}, PASTED_WITHIN_MS);
      this.#field.value = '';
      this.#field.focus({preventScroll: true});
      return;
    }
    const plain = !event.metaKey && ((!event.ctrlKey && !event.altKey) || event.getModifierState('AltGraph'));
    if (document.activeElement === this.#field && plain && (event.key === 'Dead' || [...event.key].length === 1)) {
      // A key that types. What it types says whether the guest's own layout gives the same: then it is that
      // key, else it is text (another layout, an input method that commits without composing).
      const character = usCharacter(event.code, event.shiftKey, event.getModifierState('CapsLock'));
      if (event.key !== 'Dead') this.#wait({code: event.code, character, go}, TYPED_WITHIN_MS);
      return;
    }
    event.preventDefault();
    go();
  }

  #keyup(event) {
    if (this.#waiting?.code === event.code) this.#release();
    if (!this.#down.has(event.code)) return; // the input method's, or let go of already
    event.preventDefault();
    this.#key(event, false);
  }

  // ---- Text ---------------------------------------------------------------------------------------

  #commit(text, id = this.#seat.text?.id) {
    if (text && id) this.#post({type: 'ime_commit', id, text});
  }

  #beforeinput(event) {
    if (event.isComposing || this.#composing) return;
    switch (event.inputType) {
    case 'insertText':
    case 'insertReplacementText': {
      event.preventDefault();
      const text = event.data ?? event.dataTransfer?.getData('text/plain') ?? '';
      const same = this.#waiting && !this.#waiting.paste && text === this.#waiting.character;
      if (this.#waiting && !this.#waiting.paste) this.#release(same);
      if (!same) this.#commit(text);
      break;
    }
    // A phone's keyboard, whose keys have no code.
    case 'insertLineBreak': event.preventDefault(), this.#tap('Enter', true), this.#tap('Enter', false); break;
    case 'deleteContentBackward': event.preventDefault(), this.#tap('Backspace', true), this.#tap('Backspace', false); break;
    }
  }

  #compose(event) {
    if (event.type === 'compositionstart') {
      this.#release(false); // the key that began it is part of the text
      this.#composing = this.#seat.text?.id ?? 0;
    } else if (event.type === 'compositionupdate') {
      if (this.#composing) this.#post({type: 'ime_preedit', id: this.#composing, text: event.data});
    } else {
      const id = this.#composing;
      this.#composing = 0;
      if (event.data) this.#commit(event.data, id);
      else if (id) this.#post({type: 'ime_preedit', id, text: ''});
      setTimeout(() => { if (!this.#composing) this.#field.value = ''; }); // the browser is not done with it
    }
  }

  // ---- The clipboard ------------------------------------------------------------------------------

  clipboard({text, png}) {
    this.#guestText = text ?? null;
    this.#unwritten = {text, png};
    this.#write();
  }

  // The browser takes it for a few seconds after a key or a click only: what it refuses waits for the next one.
  async #write() {
    const copied = this.#unwritten;
    if (!copied || !navigator.clipboard) return;
    this.#unwritten = null;
    try {
      if (copied.text !== undefined) await navigator.clipboard.writeText(copied.text);
      else await navigator.clipboard.write([new ClipboardItem({'image/png': new Blob([copied.png], {type: 'image/png'})})]);
    } catch {
      this.#unwritten ??= copied; // not when the guest copied something else since
    }
  }

  #give(text) {
    if (!text || text === this.#guestText) return;
    this.#guestText = text;
    this.#unwritten = null; // the person copied something newer
    this.#post({type: 'clipboard', text});
  }

  async #paste(event) {
    event.preventDefault();
    const text = event.clipboardData?.getData('text/plain');
    const image = [...(event.clipboardData?.files ?? [])].find(file => file.type === 'image/png');
    if (text) this.#give(text);
    else if (image) {
      const waiting = this.#waiting;
      clearTimeout(waiting?.timer); // the key waits for the picture, which is there as soon as it is read
      const png = new Uint8Array(await image.arrayBuffer());
      this.#guestText = null;
      this.#post({type: 'clipboard', png});
      if (waiting !== this.#waiting) return;
    }
    if (this.#waiting?.paste) this.#release();
  }

  // For a program's own Paste, which no browser tells of: where the person allowed this page to read the
  // clipboard, the guest has it whenever the page is come back to. Nothing asks for that here.
  async #look() {
    try {
      const {state} = await navigator.permissions.query({name: 'clipboard-read'});
      if (state === 'granted') this.#give(await navigator.clipboard.readText());
    } catch {} // a browser that has no such permission
  }

  // ---- The pointer ----------------------------------------------------------------------------------

  #at(event) {
    const rect = this.#element.getBoundingClientRect();
    return {x: event.clientX - rect.left, y: event.clientY - rect.top};
  }

  async #lock() {
    const wanted = this.#seat.lock;
    if (!wanted) {
      if (!this.#locked) return;
      this.#letGo = true;
      document.exitPointerLock();
    } else if (!this.#locked) {
      try {
        await this.#element.requestPointerLock?.();
      } catch {} // the next click asks again: some browsers give it to a click only
    } else {
      this.#locked = wanted; // another window's now, which the browser need not know
      this.#post({type: 'pointer_locked', id: wanted, held: true});
    }
  }

  #lockChanged() {
    const held = document.pointerLockElement === this.#element;
    if (held === Boolean(this.#locked)) return;
    const id = held ? this.#seat.lock : this.#locked;
    if (held && !id) return document.exitPointerLock(); // not wanted any more
    this.#locked = held ? id : 0;
    this.#post({type: 'pointer_locked', id, held});
    // Esc gave the pointer back, and the browser kept the key: the program has it too (its menu, mostly).
    if (!held && !this.#letGo && document.hasFocus()) this.#tap('Escape', true), this.#tap('Escape', false);
    this.#letGo = false;
    this.#settle();
  }

  #button(button, pressed) { this.#post({type: 'button', button, pressed}); }

  #pointer(event) {
    const touch = event.pointerType === 'touch';
    switch (event.type) {
    case 'pointermove':
      if (touch) return this.#touch(event, 'move');
      if (this.#locked) {
        if (event.movementX || event.movementY) this.#post({type: 'relative_pointer', dx: event.movementX, dy: event.movementY});
      } else {
        this.#post({type: 'pointer', ...this.#at(event)});
      }
      // A second button while one is held is a move to the browser.
      if (event.button >= 0) this.#button(event.button, Boolean(event.buttons & BUTTON_BITS[event.button]));
      break;
    case 'pointerdown':
      this.#release();
      this.#focus();
      this.#write();
      if (!this.#locked) this.#element.setPointerCapture(event.pointerId);
      if (touch) return this.#touch(event, 'down');
      if (!this.#locked) this.#post({type: 'pointer', ...this.#at(event)});
      this.#button(event.button, true);
      if (this.#seat.lock && !this.#locked) this.#lock();
      break;
    case 'pointerup':
      this.#write();
      if (touch) this.#touch(event, 'up');
      else this.#button(event.button, false);
      break;
    case 'pointercancel':
      if (touch) this.#touch(event, 'cancel');
      break;
    case 'pointerleave':
      if (!touch && !this.#locked) this.#post({type: 'leave'});
      break;
    }
  }

  // A finger of a touchscreen is a finger, each by its pointerId (desktop.mjs, `touch`); the mouse and a pen
  // are the pointer.
  #touch(event, phase) { this.#post({type: 'touch', id: event.pointerId, phase, ...this.#at(event)}); }

  #listen() {
    const element = this.#element, field = this.#field;
    for (const type of ['pointermove', 'pointerdown', 'pointerup', 'pointercancel', 'pointerleave'])
      element.addEventListener(type, event => this.#pointer(event));
    element.addEventListener('mousedown', event => event.preventDefault()); // it would take the keyboard from the field
    element.addEventListener('contextmenu', event => event.preventDefault());
    element.addEventListener('wheel', event => {
      event.preventDefault();
      const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? element.clientHeight : 1; // lines, pages
      this.#post({type: 'wheel', dx: event.deltaX * unit, dy: event.deltaY * unit});
    }, {passive: false});
    element.addEventListener('keydown', event => this.#keydown(event));
    element.addEventListener('keyup', event => this.#keyup(event));
    element.addEventListener('focusin', () => this.#settle());
    element.addEventListener('focusout', event => {
      if (element.contains(event.relatedTarget)) return;
      this.#release();
      this.#down.clear();
      this.#post({type: 'keys_up'}); // no keyup comes from here on
    });
    field.addEventListener('beforeinput', event => this.#beforeinput(event));
    for (const type of ['compositionstart', 'compositionupdate', 'compositionend'])
      field.addEventListener(type, event => this.#compose(event));
    element.addEventListener('paste', event => this.#paste(event));
    document.addEventListener('pointerlockchange', () => this.#lockChanged());
    addEventListener('focus', () => this.#look());
  }
}
