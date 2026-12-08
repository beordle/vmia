// The embedder of vmia.wasm (runtime/tools/build_wasm.sh; refactor/34-wasm.md, sections 4 and 13):
// instantiates the module, gives it the little of WASI it imports, hands it root file system
// images, and runs an instance a step at a time from the event loop, which it never blocks.
//
// Only what every JavaScript host has is used here: WebAssembly, performance, crypto and timers,
// so the same file serves a page and Node. Where the bytes come from and where output goes is the
// caller's: node.mjs is the command line for Node.
//
//   const vmia = await Vmia.load(wasmBytes, {stdout: bytes => ..., stderr: bytes => ...});
//   vmia.image('alpine', packBytes);                 // an ELFROOT pack (tools/pack_rootfs.py)
//   const status = await vmia.run(['run', 'alpine', '/bin/busybox', 'sh', '-c', 'ls / | wc -l']);
//
// run resolves with the instance's exit status: the guest's, 125 when vmia could not start it, 2
// for a command line it does not understand, as `vmia run` exits. stdin(bytes) and stdinEnd() feed
// the guest's standard input while it runs; without them it reads end of file once stdinEnd is
// called (run calls it when the caller set no `stdin: true`).
//
// A terminal (refactor/39-terminals.md, section 4): with `terminal: {cols, rows}` the guest's
// standard streams are a pseudo-terminal of that size (`vmia run -t --tty-size COLSxROWS`), its
// controlling terminal. input(bytes) is what is typed or pasted at it (^C, ^D and the rest work
// as the guest's terminal modes say), stdout gets the screen's bytes, and resize(cols, rows)
// tells the guest the window's new size (SIGWINCH):
//
//   const running = vmia.run(['run', '-w', '/root', 'alpine', '/bin/sh', '-l'], {terminal: {cols: 80, rows: 24}});
//   vmia.input(new TextEncoder().encode('ls\r'));
//   vmia.resize(100, 30);
//
// Code made ahead of time (refactor/39-aot.md, section 6): before run, aot(index, load) hands the
// module an image of modules (vmia-aot-build --target wasm32) and the function that gets one of its
// modules by name (the hex SHA-256 of its bytes): a Uint8Array, or a promise of one, when a block of
// it is about to run. aotProfile() is the profile `--debug aot-profile` recorded, for vmia-aot-build.
//
// A display (refactor/40-display.md): with `output.display` and `vmia run --gui ...`, the guest has a
// Wayland compositor (WAYLAND_DISPLAY), and each window it shows comes to the display's methods:
//
//   create({id, width, height, title, decorated, parent, x, y}) -> true when it is shown
//   destroy(id), title(id, text), resize(id, width, height), move(id, x, y) (a popup's place on its
//   parent), request(id, what, argument) ('move', 'resize' with edges, 'minimize', 'maximize' 0|1, 'fullscreen' 0|1),
//   clipboard(text): the guest copied text
//   present(id, pixels, {width, height, stride, scale, alpha}): a frame, `pixels` a Uint8Array of the
//     module's memory (B, G, R, A bytes; A is 255 without `alpha`), valid only during the call
//
// Input goes back with pointer(id, x, y), button(id, code, pressed), axis(id, axis, value),
// leave(id), key(id, code, pressed, modifiers, locked), focus(id, focused), configure(id, width,
// height, maximized, resizing), close(id) and clipboard(text): coordinates in the window's logical
// pixels, codes Linux's evdev ones (BTN_LEFT 0x110, KEY_A 30), modifiers display_hal.h's bits.
// screen(width, height, scale), before run, is the size of the screen the guest is told of.
//
// A GPU (refactor/41-gpu.md): with `output.gl`, an object whose imports(memory) is the module "gl"
// the GPU's GL calls import (embed/web/gl.mjs makes one on WebGL2; `memory()` is the module's
// memory), `vmia run --gpu ...` gives the guest /dev/dri/renderD128. Without one, --gpu fails.

const STEP_WAIT = -1n; // instance_step (core/instance/launch.h): nothing to do until an event
const STEP_DONE = -2n; // the instance ended
const SLICE_NS = 20_000_000n; // how long one step may run before the event loop has its turn

// The module through which vmia.wasm calls a block of a module made ahead of time: call(function,
// context, fuel) is call_indirect of the blocks' table, (i32 context, i32 fuel) -> i32 (the
// imports "vmia" "aot_call" and "vmia" "table"; runtime/arch/ir/wasm.h).
const AOT_TRAMPOLINE = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x0e, 0x02, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, // types
  0x02, 0x10, 0x01, 0x04, 0x76, 0x6d, 0x69, 0x61, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x00, // import
  0x03, 0x02, 0x01, 0x01, // one function of type 1
  0x07, 0x08, 0x01, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00, // export "call"
  0x0a, 0x0d, 0x01, 0x0b, 0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b, // its code
]);

// The module "gl" of an embedder without a GL: no context can be made (host/wasm/gl.c), and no
// other command is called then.
function noGl(module) {
  const commands = {};
  for (const {module: from, name} of WebAssembly.Module.imports(module)) if (from === 'gl') commands[name] = () => 0;
  return commands;
}

// WASI errno values (wasi_snapshot_preview1).
const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;

class Exit extends Error {
  constructor(code) {
    super(`exit ${code}`);
    this.code = code;
  }
}

// The event loop's next turn, as soon as it can be had: setImmediate where there is one (Node), a
// message to ourselves elsewhere (a page clamps setTimeout(0) to 4 ms after a few nestings).
const nextTurn = (() => {
  if (typeof setImmediate === 'function') return () => new Promise(resolve => setImmediate(resolve));
  if (typeof MessageChannel === 'function') {
    const channel = new MessageChannel();
    const waiting = [];
    channel.port1.onmessage = () => waiting.shift()?.();
    return () => new Promise(resolve => { waiting.push(resolve); channel.port2.postMessage(0); });
  }
  return () => new Promise(resolve => setTimeout(resolve, 0));
})();

// Nanoseconds since the page or the process started, on the monotonic clock the module reads.
const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));

export class Vmia {
  // `module`: a WebAssembly.Module or the bytes of vmia.wasm. `output.stdout` and `output.stderr`
  // take a Uint8Array each time the module writes (the guest's standard output and error, and
  // vmia's own messages on the latter); the array is the caller's to keep.
  static async load(module, output = {}) {
    const vmia = new Vmia(output);
    const compiled = module instanceof WebAssembly.Module ? module : await WebAssembly.compile(module);
    // The blocks' table: slot 0 is no block (arch/ir/wasm.h, IrWasmJump).
    vmia.#table = new WebAssembly.Table({element: 'anyfunc', initial: 1});
    const trampoline = await WebAssembly.instantiate(AOT_TRAMPOLINE, {vmia: {table: vmia.#table}});
    const imports = {wasi_snapshot_preview1: vmia.#wasi(), vmia: {
      aot_load: (number, sha256, functions) => vmia.#aotLoad(number, sha256, functions),
      aot_call: trampoline.instance.exports.call,
      ...vmia.#displayImports(),
    }};
    imports.gl = output.gl?.imports(() => vmia.#exports.memory) ?? noGl(compiled);
    const instance = await WebAssembly.instantiate(compiled, imports);
    vmia.#exports = instance.exports;
    vmia.#exports._initialize();
    return vmia;
  }

  #exports;
  #output;
  #table; // the blocks of the modules made ahead of time
  #aotModule = null; // aot()'s load
  #started = false;
  #wake = null; // resolves the wait of a step that had nothing to do
  #input = []; // standard input not yet taken
  #inputEnded = false; // no more comes
  #inputClosed = false; // and the module was told so
  #size = null; // the terminal's size, when it changed before the instance started

  constructor(output) {
    this.#output = output;
  }

  #bytes() { return new Uint8Array(this.#exports.memory.buffer); }
  #view() { return new DataView(this.#exports.memory.buffer); }

  // A copy of `bytes` in the module's memory, which the module keeps.
  #copyIn(bytes) {
    const at = this.#exports.vmia_alloc(bytes.length);
    if (!at) throw new Error('vmia: no memory in the module');
    this.#bytes().set(bytes, at);
    return at;
  }

  #string(text) {
    return this.#copyIn(new TextEncoder().encode(text + '\0'));
  }

  // The root file system image `name`: `vmia run NAME ...` runs in it.
  image(name, bytes) {
    const at = this.#copyIn(bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
    if (this.#exports.vmia_image(this.#string(name), at, bytes.byteLength ?? bytes.length))
      throw new Error('vmia: no memory for the image');
  }

  // The image of modules made ahead of time (`index`, its bytes) and `load(name)`, which gives the
  // bytes of the module of that name (a Uint8Array, or a promise of one). False when the module does
  // not take the image (made by another build: it says why on stderr, and interprets).
  aot(index, load) {
    const bytes = index instanceof Uint8Array ? index : new Uint8Array(index);
    if (this.#exports.vmia_aot_index(this.#copyIn(bytes), bytes.length)) return false;
    this.#aotModule = load;
    return true;
  }

  // The profile of the blocks the interpreter ran (`run --debug aot-profile ...`), as text.
  aotProfile() {
    const size = this.#exports.vmia_aot_profile(0, 0);
    const at = this.#exports.vmia_alloc(size + 1);
    this.#exports.vmia_aot_profile(at, size + 1);
    const text = new TextDecoder().decode(this.#bytes().subarray(at, at + size));
    this.#exports.vmia_free(at);
    return text;
  }

  // The import "aot_load": module `number`, whose name is the SHA-256 at `sha256`, of `functions`
  // blocks, into the blocks' table. Where its first block went, or 0 when it comes later
  // (vmia_aot_ready), or -1.
  #aotLoad(number, sha256, functions) {
    if (!this.#aotModule) return -1;
    const name = Array.from(this.#bytes().subarray(sha256, sha256 + 32), b => b.toString(16).padStart(2, '0')).join('');
    const place = compiled => {
      const base = this.#table.grow(functions);
      new WebAssembly.Instance(compiled, {vmia: {
        memory: this.#exports.memory, table: this.#table,
        base: new WebAssembly.Global({value: 'i32', mutable: false}, base),
        helper: this.#exports.vmia_aot_helper, op: this.#exports.vmia_aot_op,
      }});
      return base;
    };
    const later = bytes => Promise.resolve(bytes)
      .then(b => WebAssembly.compile(b))
      .then(place)
      .then(base => this.#exports.vmia_aot_ready(number, base), () => this.#exports.vmia_aot_ready(number, 0));
    try {
      const got = this.#aotModule(name);
      if (got instanceof Uint8Array) {
        try {
          return place(new WebAssembly.Module(got)); // where compiling at once is allowed
        } catch (error) {
          if (!(error instanceof RangeError)) return -1;
        }
      }
      later(got);
      return 0;
    } catch {
      return -1;
    }
  }

  // The imports display/display_wasm.c calls: the windows of the guest's compositor.
  #displayImports() {
    const text = (at, length) => new TextDecoder().decode(this.#bytes().subarray(at, at + length));
    const to = (method, ...args) => this.#output.display?.[method]?.(...args);
    const requests = ['', 'move', 'resize', 'minimize', 'maximize', 'fullscreen'];
    return {
      display_create: (id, width, height, title, length, flags, parent, x, y) =>
        to('create', {id, width, height, title: text(title, length), decorated: !(flags & 1), parent, x, y}) ? 0 : 1,
      display_destroy: id => to('destroy', id),
      display_title: (id, title, length) => to('title', id, text(title, length)),
      display_resize: (id, width, height) => to('resize', id, width, height),
      display_move: (id, x, y) => to('move', id, x, y),
      display_request: (id, what, argument) => to('request', id, requests[what] ?? '', argument),
      display_clipboard: (at, length) => to('clipboard', text(at, length)),
      display_present: (id, pixels, width, height, stride, scale, alpha) =>
        to('present', id, new Uint8Array(this.#exports.memory.buffer, pixels, stride * (height - 1) + width * 4),
           {width, height, stride, scale, alpha: alpha !== 0}),
    };
  }

  // Input to the guest's compositor (the class comment). Each is taken at the module's next step.
  #display(name, ...args) {
    this.#exports[`vmia_display_${name}`](...args);
    this.#poke();
  }
  screen(width, height, scale = 1) { this.#exports.vmia_display_screen(width, height, scale); }
  pointer(id, x, y) { this.#display('motion', id, x, y); }
  button(id, code, pressed) { this.#display('button', id, code, pressed ? 1 : 0); }
  axis(id, axis, value) { this.#display('axis', id, axis, value); }
  leave(id) { this.#display('leave', id); }
  key(id, code, pressed, modifiers = 0, locked = 0) { this.#display('key', id, code, pressed ? 1 : 0, modifiers, locked); }
  focus(id, focused) { this.#display('focus', id, focused ? 1 : 0); }
  configure(id, width, height, maximized = false, resizing = false) {
    this.#display('configure', id, width, height, maximized ? 1 : 0, resizing ? 1 : 0);
  }
  close(id) { this.#display('close', id); }
  clipboard(text) {
    const bytes = new TextEncoder().encode(text);
    this.#display('clipboard', this.#copyIn(bytes), bytes.length);
  }

  // Standard input for the guest; taken as the guest reads it.
  stdin(bytes) {
    if (this.#inputEnded) return;
    this.#input.push(bytes);
    this.#poke();
  }

  // What is typed at the terminal (run's `terminal`): taken as the guest's terminal takes it.
  input(bytes) {
    this.stdin(bytes);
  }

  // The terminal's new size, in character cells.
  resize(cols, rows) {
    if (!(cols > 0 && rows > 0)) return;
    if (!this.#started) {
      this.#size = {cols, rows};
      return;
    }
    this.#exports.vmia_resize(cols, rows);
    this.#poke();
  }

  stdinEnd() {
    this.#inputEnded = true;
    this.#poke();
  }

  #poke() {
    const wake = this.#wake;
    this.#wake = null;
    wake?.();
  }

  // Hands the module what of standard input it takes now: whether it took anything, or heard of
  // the end.
  #feedInput() {
    let moved = false;
    while (this.#input.length) {
      const chunk = this.#input[0];
      const at = this.#copyIn(chunk);
      const taken = this.#exports.vmia_stdin(at, chunk.length);
      this.#exports.vmia_free(at);
      if (taken < 0) { // nobody reads it any more
        this.#input = [];
        this.#inputEnded = this.#inputClosed = true;
        return moved;
      }
      moved ||= taken > 0;
      if (taken < chunk.length) {
        this.#input[0] = chunk.subarray(taken);
        return moved;
      }
      this.#input.shift();
    }
    if (this.#inputEnded && !this.#inputClosed) {
      this.#exports.vmia_stdin_end();
      this.#inputClosed = true;
      moved = true;
    }
    return moved;
  }

  // Runs `vmia ARGS...` (`run IMAGE PROGRAM [ARG...]` with run's options) to its end. One instance
  // per module. `options.stdin`: the caller feeds standard input (stdin, stdinEnd); else the guest
  // reads end of file.
  async run(args, options = {}) {
    if (this.#started) throw new Error('vmia: one instance per module');
    this.#started = true;
    let words = ['vmia', ...args];
    const size = options.terminal && (this.#size ?? options.terminal);
    if (size) {
      // The command's options, after its name: -t, and the terminal's size.
      const cols = Math.max(1, Math.floor(size.cols || 80)), rows = Math.max(1, Math.floor(size.rows || 24));
      words = ['vmia', args[0], '-t', '--tty-size', `${cols}x${rows}`, ...args.slice(1)];
    } else if (!options.stdin) {
      this.#inputEnded = true;
    }
    const argv = this.#exports.vmia_alloc(4 * words.length + 4);
    words.forEach((word, i) => this.#view().setUint32(argv + 4 * i, this.#string(word), true));
    this.#view().setUint32(argv + 4 * words.length, 0, true);
    const started = this.#exports.vmia_main(words.length, argv);
    if (started) return started;
    const status = this.#exports.vmia_alloc(4);
    for (;;) {
      this.#feedInput();
      const next = this.#exports.vmia_step(SLICE_NS, status);
      if (next === STEP_DONE) return this.#view().getInt32(status, true);
      if (next === 0n) {
        await nextTurn();
        continue;
      }
      // A reader that drained the pipe during the step takes more now.
      if (this.#feedInput()) continue;
      // Nothing to do until standard input comes, or the deadline (on the monotonic clock) passes.
      await new Promise(resolve => {
        this.#wake = resolve;
        if (next !== STEP_WAIT) {
          const ms = Number(next - monotonicNs()) / 1e6;
          setTimeout(() => this.#poke(), Math.max(0, Math.ceil(ms)));
        }
      });
    }
  }

  // The part of WASI preview 1 the module imports: its standard streams, clocks, random bytes and
  // exit. It has no files of the host's, and no environment (the GPU's code, third_party/
  // virglrenderer, looks for some: it finds none).
  #wasi() {
    const vmia = this;
    const write = (fd, iovs, count, written) => {
      const sink = fd === 1 ? vmia.#output.stdout : fd === 2 ? vmia.#output.stderr : undefined;
      if (fd !== 1 && fd !== 2) return EBADF;
      const view = vmia.#view();
      let total = 0;
      for (let i = 0; i < count; ++i) {
        const base = view.getUint32(iovs + 8 * i, true), length = view.getUint32(iovs + 8 * i + 4, true);
        if (length && sink) sink(vmia.#bytes().slice(base, base + length));
        total += length;
      }
      view.setUint32(written, total, true);
      return ESUCCESS;
    };
    return {
      fd_write: write,
      fd_close: () => ESUCCESS,
      fd_seek: () => ESPIPE,
      // Standard streams are character devices that cannot seek: wasi-libc then buffers by line.
      fd_fdstat_get(fd, out) {
        if (fd > 2) return EBADF;
        const view = vmia.#view();
        view.setUint8(out, 2); // __WASI_FILETYPE_CHARACTER_DEVICE
        view.setUint16(out + 2, 0, true);
        view.setBigUint64(out + 8, 0n, true);
        view.setBigUint64(out + 16, 0n, true);
        return ESUCCESS;
      },
      // No files of the host's: no directory is opened for the module (wasi-libc asks at start),
      // and every other descriptor is not one.
      fd_prestat_get: () => EBADF,
      fd_prestat_dir_name: () => EBADF,
      fd_fdstat_set_flags: () => EBADF,
      fd_read: () => EBADF,
      path_open: () => EBADF,
      environ_sizes_get(count, size) {
        vmia.#view().setUint32(count, 0, true);
        vmia.#view().setUint32(size, 0, true);
        return ESUCCESS;
      },
      environ_get: () => ESUCCESS,
      // 0 realtime, 1 monotonic, 2 and 3 the process's and the thread's CPU time, which the module
      // only uses as clocks that move forward (host/wasm/host_sync.c).
      clock_time_get(id, precision, out) {
        if (id > 3) return EINVAL;
        vmia.#view().setBigUint64(out, id === 0 ? realtimeNs() : monotonicNs(), true);
        return ESUCCESS;
      },
      random_get(at, length) {
        // getRandomValues fills at most 64 KiB at a time.
        for (let done = 0; done < length; done += 65536)
          crypto.getRandomValues(new Uint8Array(vmia.#exports.memory.buffer, at + done, Math.min(65536, length - done)));
        return ESUCCESS;
      },
      proc_exit(code) {
        throw new Exit(code);
      },
    };
  }
}
