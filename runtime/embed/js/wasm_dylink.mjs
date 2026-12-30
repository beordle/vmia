// Dynamic linker (dylink.0 + dlopen/dlsym/dlclose) for VMIA native wasm32 guests.
//
// Implements LLVM's WebAssembly dynamic linking ABI (dylink.0 custom section,
// GOT.mem / GOT.func globals, shared WebAssembly.Memory & WebAssembly.Table)
// without WASI or Emscripten JS glue. Keeps cross-instance calls as ordinary
// call / call_indirect (no return_call_indirect) for iOS Safari/WKWebView safety.

import {isEnd} from './guest_exit.mjs';
import {instrumentNativeWasm} from './wasm_stream_instrument.mjs';

function readULEB(bytes, off) {
  let val = 0, shift = 0;
  while (off < bytes.length) {
    const b = bytes[off++];
    val |= (b & 0x7f) << shift;
    if ((b & 0x80) === 0) break;
    shift += 7;
  }
  return [val >>> 0, off];
}

// Parse LLVM's dylink.0 custom section from a compiled WebAssembly.Module.
// Returns null if the module has no dylink.0 section (ordinary static wasm).
export function parseDylinkSection(mod) {
  const secs = WebAssembly.Module.customSections(mod, 'dylink.0');
  if (!secs || secs.length === 0) return null;
  const bytes = new Uint8Array(secs[0]);
  const info = {
    memSize: 0,
    memAlign: 0,
    tableSize: 0,
    tableAlign: 0,
    needed: [],
  };
  let off = 0;
  while (off < bytes.length) {
    const subType = bytes[off++];
    if (off >= bytes.length) break;
    let subSize;
    [subSize, off] = readULEB(bytes, off);
    const end = Math.min(off + subSize, bytes.length);
    if (subType === 1) { // WASM_DYLINK_MEM_INFO
      if (off < end) [info.memSize, off] = readULEB(bytes, off);
      if (off < end) [info.memAlign, off] = readULEB(bytes, off);
      if (off < end) [info.tableSize, off] = readULEB(bytes, off);
      if (off < end) [info.tableAlign, off] = readULEB(bytes, off);
    } else if (subType === 2) { // WASM_DYLINK_NEEDED
      let count = 0;
      if (off < end) [count, off] = readULEB(bytes, off);
      const dec = new TextDecoder();
      for (let i = 0; i < count && off < end; i++) {
        let len;
        [len, off] = readULEB(bytes, off);
        if (off + len > end) break;
        info.needed.push(dec.decode(bytes.subarray(off, off + len)));
        off += len;
      }
    }
    off = end;
  }
  return info;
}

function alignUp(val, alignPow2) {
  const a = 1 << Math.min(alignPow2, 16);
  return ((val + a - 1) & ~(a - 1)) >>> 0;
}

const DEFAULT_SEARCH_PATHS = ['/usr/lib/wasm32', '/lib/wasm32', '/lib', '/usr/lib', '/usr/local/lib', '.'];

function normalizeVfsPath(p) {
  const isAbs = p.startsWith('/');
  const parts = [];
  for (const seg of p.split('/')) {
    if (!seg || seg === '.') continue;
    if (seg === '..') {
      if (parts.length > 0 && parts[parts.length - 1] !== '..') parts.pop();
      else if (!isAbs) parts.push('..');
    } else {
      parts.push(seg);
    }
  }
  return (isAbs ? '/' : '') + parts.join('/') || (isAbs ? '/' : '.');
}

export class WasmDylinkContext {
  constructor({memory, table, stackPointer, asyncGlobal, syscallFn, readFileFn, fpEmulateFn}) {
    this.memory = memory;
    this.table = table;
    this.stackPointer = stackPointer;
    this.asyncGlobal = asyncGlobal;
    this.syscallFn = syscallFn;
    this.readFileFn = readFileFn;
    this.fpEmulateFn = fpEmulateFn || (b => b);

    // Shared GOT globals (GOT.mem / GOT.func) lazily created on demand
    this.gotMem = new Map();
    this.gotFunc = new Map();
    // Resolved symbols: name -> { kind: 'function'|'memory', fn?, addr?, tableIdx? }
    this.symbols = new Map();
    // Deferred JS trampolines used ONLY to break circular direct-import cycles
    this.deferredCalls = new Map();
    // Loaded shared libraries: handle -> libRecord (handle 1 is reserved for dlopen(NULL) main program)
    this.libs = new Map();
    this.libsByName = new Map();
    this.libsByPath = new Map();
    this.loadingPaths = new Set(); // cycle guard for mutually NEEDED shared libraries
    this.nextHandle = 2;
    this.mainInstance = null;
    this.mainModule = null;
    this.mainExports = new Map();
    this.mainMemBase = 0;
    this.mainMemSize = 0;
    this.mainTableBase = 0;
    this.mainTableSize = 0;
    this.mainPath = null; // lazily resolved from /proc/self/cmdline
    this.currentDlsymCaller = 1; // handle of module currently calling dlsym() (1 = main)
    this.mainDynamicAsyncBase = false;
    this.isPicMain = false;
    this.extraSearchPaths = null; // lazily parsed from /proc/self/environ + run -e LD_LIBRARY_PATH
    this.seedSearchPaths = [];
    this.cppExceptionTag = typeof WebAssembly.Tag === 'function'
      ? new WebAssembly.Tag({parameters: ['i32']})
      : null;
    this.cLongjmpTag = typeof WebAssembly.Tag === 'function'
      ? new WebAssembly.Tag({parameters: ['i32']})
      : null;
    this.cppExceptionTagUsed = false;
    this.cLongjmpTagUsed = false;
  }

  #getGotMem(name) {
    let g = this.gotMem.get(name);
    if (!g) {
      const sym = this.symbols.get(name);
      const initial = (sym && sym.kind === 'memory') ? sym.addr : 0;
      g = new WebAssembly.Global({value: 'i32', mutable: true}, initial);
      this.gotMem.set(name, g);
    }
    return g;
  }

  #getGotFunc(name) {
    let g = this.gotFunc.get(name);
    if (!g) {
      const sym = this.symbols.get(name);
      let initial = 0;
      if (sym && sym.kind === 'function') {
        initial = this.#ensureTableSlot(name, sym);
      }
      g = new WebAssembly.Global({value: 'i32', mutable: true}, initial);
      this.gotFunc.set(name, g);
    }
    return g;
  }

  #ensureTableSlot(name, sym) {
    if (sym.tableIdx !== undefined && sym.tableIdx >= 16) return sym.tableIdx;
    // Reserve slots 0..15 so no function pointer ever collides with NULL/SIG_DFL/SIG_IGN/SIG_HOLD.
    if (this.table.length < 16) this.table.grow(16 - this.table.length);
    const idx = this.table.length;
    this.table.grow(1);
    this.table.set(idx, sym.fn);
    sym.tableIdx = idx;
    return idx;
  }

  #getDeferredFn(name) {
    let entry = this.deferredCalls.get(name);
    if (!entry) {
      entry = {target: null, wrapper: null};
      entry.wrapper = (...args) => {
        if (!entry.target) {
          const sym = this.symbols.get(name);
          if (sym && sym.kind === 'function') entry.target = sym.fn;
          else throw new Error(`vmia dylink: unresolved symbol '${name}'`);
        }
        return entry.target(...args);
      };
      this.deferredCalls.set(name, entry);
    }
    return entry.wrapper;
  }

  // Register all exports from an instantiated module (main or .so) into global symbol/GOT tables.
  registerExports(instance, memBase, isGlobal = true) {
    const expMap = new Map();
    for (const [name, val] of Object.entries(instance.exports)) {
      if (name === 'memory' || name === '__indirect_function_table' ||
          name === '__wasm_call_ctors' || name === '__wasm_apply_data_relocs' ||
          name === '_start' || name === '__stack_pointer' || name === '__dso_handle') {
        continue;
      }
      if (typeof val === 'function') {
        const sym = {kind: 'function', fn: val, tableIdx: undefined};
        expMap.set(name, sym);
        if (isGlobal && !this.symbols.has(name)) {
          this.symbols.set(name, sym);
          const def = this.deferredCalls.get(name);
          if (def) def.target = val;
          const gf = this.gotFunc.get(name);
          if (gf) gf.value = this.#ensureTableSlot(name, sym);
        }
      } else if (val instanceof WebAssembly.Global) {
        // In LLVM dylink.0 PIC modules, exported data globals hold the offset relative to __memory_base
        // (except in non-PIC static main modules where they hold absolute addresses, memBase === 0).
        const raw = Number(val.value) >>> 0;
        const addr = (memBase + raw) >>> 0;
        const sym = {kind: 'memory', addr};
        expMap.set(name, sym);
        if (isGlobal && !this.symbols.has(name)) {
          this.symbols.set(name, sym);
          const gm = this.gotMem.get(name);
          if (gm) gm.value = addr;
        }
      } else if (typeof WebAssembly.Tag === 'function' && val instanceof WebAssembly.Tag) {
        if (isGlobal && name === '__cpp_exception' && !this.cppExceptionTagUsed) {
          this.cppExceptionTag = val;
          this.cppExceptionTagUsed = true;
        } else if (isGlobal && name === '__c_longjmp' && !this.cLongjmpTagUsed) {
          this.cLongjmpTag = val;
          this.cLongjmpTagUsed = true;
        }
      }
    }
    if (instance === this.mainInstance) this.mainExports = expMap;
    return expMap;
  }

  // Allocate clean linear memory pages via memory.grow() (never re-enters guest malloc).
  allocPages(byteSize, alignPow2) {
    const size = Math.max(alignUp(byteSize, alignPow2), 64);
    const pages = Math.max(1, (size + 65535) >>> 16);
    const prevPages = this.memory.grow(pages);
    return (prevPages << 16) >>> 0;
  }

  allocTable(tableSize) {
    // Reserve table slots 0..15 so real function pointers never collide with SIG_DFL(0)/SIG_IGN(1)/SIG_HOLD(2).
    if (this.table.length < 16) this.table.grow(16 - this.table.length);
    const base = this.table.length;
    if (tableSize > 0) this.table.grow(tableSize);
    return base;
  }

  buildImports(mod, memBase, tableBase, dynamicAsyncBase, isGlobal = true, localGot = null, callerHandleBox = null) {
    const vmiaImports = {
      syscall: (nr, a0, a1, a2, a3, a4, a5) =>
        this.syscallFn(nr, a0, a1, a2, a3, a4, a5, false),
      syscall_noblock: (nr, a0, a1, a2, a3, a4, a5) =>
        this.syscallFn(nr, a0, a1, a2, a3, a4, a5, true),
    };
    if (dynamicAsyncBase && this.asyncGlobal) {
      vmiaImports.__async_base = this.asyncGlobal;
    }

    const envImports = {
      memory: this.memory,
      __indirect_function_table: this.table,
      __memory_base: new WebAssembly.Global({value: 'i32', mutable: false}, memBase),
      __table_base: new WebAssembly.Global({value: 'i32', mutable: false}, tableBase),
      __stack_pointer: this.stackPointer,
    };
    const gotMemImports = {};
    const gotFuncImports = {};
    const selfExports = (!isGlobal && localGot)
      ? new Set(WebAssembly.Module.exports(mod).map(e => e.name))
      : null;

    for (const imp of WebAssembly.Module.imports(mod)) {
      if (imp.module === 'vmia') continue;
      if (imp.module === 'GOT.mem') {
        if (selfExports && selfExports.has(imp.name) && !this.symbols.has(imp.name)) {
          let g = localGot.mem.get(imp.name);
          if (!g) {
            g = new WebAssembly.Global({value: 'i32', mutable: true}, 0);
            localGot.mem.set(imp.name, g);
          }
          gotMemImports[imp.name] = g;
        } else {
          gotMemImports[imp.name] = this.#getGotMem(imp.name);
        }
      } else if (imp.module === 'GOT.func') {
        if (selfExports && selfExports.has(imp.name) && !this.symbols.has(imp.name)) {
          let g = localGot.func.get(imp.name);
          if (!g) {
            g = new WebAssembly.Global({value: 'i32', mutable: true}, 0);
            localGot.func.set(imp.name, g);
          }
          gotFuncImports[imp.name] = g;
        } else {
          gotFuncImports[imp.name] = this.#getGotFunc(imp.name);
        }
      } else if (imp.module === 'env') {
        if (Object.prototype.hasOwnProperty.call(envImports, imp.name)) continue;
        if (imp.kind === 'function') {
          const sym = this.symbols.get(imp.name);
          const baseFn = (sym && sym.kind === 'function') ? sym.fn : this.#getDeferredFn(imp.name);
          if (callerHandleBox && (imp.name === 'dlsym' || imp.name === '__dlsym_time64')) {
            // Tag caller handle so dlsym(RTLD_NEXT, ...) skips this DSO and searches strictly after it.
            envImports[imp.name] = (h, s) => {
              const prev = this.currentDlsymCaller;
              this.currentDlsymCaller = callerHandleBox.handle || 1;
              try { return baseFn(h, s); }
              finally { this.currentDlsymCaller = prev; }
            };
          } else {
            envImports[imp.name] = baseFn;
          }
        } else if (imp.kind === 'global') {
          if (selfExports && selfExports.has(imp.name) && !this.symbols.has(imp.name)) {
            let g = localGot.mem.get(imp.name);
            if (!g) {
              g = new WebAssembly.Global({value: 'i32', mutable: true}, 0);
              localGot.mem.set(imp.name, g);
            }
            envImports[imp.name] = g;
          } else {
            envImports[imp.name] = this.#getGotMem(imp.name);
          }
        } else if (imp.kind === 'tag') {
          if (imp.name === '__cpp_exception' && this.cppExceptionTag) {
            this.cppExceptionTagUsed = true;
            envImports[imp.name] = this.cppExceptionTag;
          } else if (imp.name === '__c_longjmp' && this.cLongjmpTag) {
            this.cLongjmpTagUsed = true;
            envImports[imp.name] = this.cLongjmpTag;
          } else if (typeof WebAssembly.Tag === 'function') {
            envImports[imp.name] = new WebAssembly.Tag({parameters: ['i32']});
          }
        }
      }
    }

    return {
      vmia: vmiaImports,
      env: envImports,
      'GOT.mem': gotMemImports,
      'GOT.func': gotFuncImports,
    };
  }

  #patchLocalGot(localGot, expMap) {
    if (!localGot) return;
    for (const [name, g] of localGot.mem.entries()) {
      const sym = expMap.get(name);
      if (sym && sym.kind === 'memory') g.value = sym.addr;
    }
    for (const [name, g] of localGot.func.entries()) {
      const sym = expMap.get(name);
      if (sym && sym.kind === 'function') g.value = this.#ensureTableSlot(name, sym);
    }
  }

  #promoteToGlobal(expMap) {
    for (const [name, sym] of expMap.entries()) {
      if (!this.symbols.has(name)) {
        this.symbols.set(name, sym);
        if (sym.kind === 'function') {
          const def = this.deferredCalls.get(name);
          if (def) def.target = sym.fn;
          const gf = this.gotFunc.get(name);
          if (gf) gf.value = this.#ensureTableSlot(name, sym);
        } else if (sym.kind === 'memory') {
          const gm = this.gotMem.get(name);
          if (gm) gm.value = sym.addr;
        }
      }
    }
  }

  #getSearchPaths() {
    if (this.extraSearchPaths === null) {
      this.extraSearchPaths = [...this.seedSearchPaths];
      const envBytes = this.readFileFn('/proc/self/environ');
      if (envBytes && envBytes.length > 0) {
        const entries = new TextDecoder().decode(envBytes).split('\0');
        for (const e of entries) {
          if (e.startsWith('LD_LIBRARY_PATH=')) {
            const dirs = e.slice('LD_LIBRARY_PATH='.length).split(':').filter(Boolean);
            for (const d of dirs) {
              if (!this.extraSearchPaths.includes(d)) this.extraSearchPaths.push(d);
            }
          }
        }
      }
    }
    return [...this.extraSearchPaths, ...DEFAULT_SEARCH_PATHS];
  }

  resolveLibraryBytes(name) {
    if (name.includes('/')) {
      const norm = normalizeVfsPath(name);
      const bytes = this.readFileFn(norm);
      if (bytes) return {path: norm, bytes};
      return null;
    }
    for (const dir of this.#getSearchPaths()) {
      const full = normalizeVfsPath(dir === '.' ? name : `${dir}/${name}`);
      const bytes = this.readFileFn(full);
      if (bytes) return {path: full, bytes};
    }
    return null;
  }

  loadLibrary(name, flags = 0x102 /* RTLD_NOW | RTLD_GLOBAL */, runCtors = true, _pendingCtors = null) {
    const isTopLevel = _pendingCtors === null;
    const pendingCtors = isTopLevel ? [] : _pendingCtors;
    const isGlobal = (flags & 0x100) !== 0;
    const reuseHandle = h => {
      const lib = this.libs.get(h);
      if (!lib) return null;
      lib.refCount++;
      if (isGlobal && !lib.isGlobal) {
        lib.isGlobal = true;
        this.#promoteToGlobal(lib.exports);
      }
      return {handle: h, error: null};
    };

    const existingByName = this.libsByName.get(name);
    if (existingByName !== undefined) {
      const r = reuseHandle(existingByName);
      if (r) return r;
    }

    const found = this.resolveLibraryBytes(name);
    if (!found) {
      return {handle: 0, error: `dlopen: cannot open shared object '${name}': No such file`};
    }

    // dlopen() of the already-loaded main executable (e.g. oneTBB pinning itself via dladdr/dlopen):
    // return handle 1 immediately instead of re-instrumenting the main binary as a shared object.
    if (this.mainRawBytes && found.bytes.byteLength === this.mainRawBytes.byteLength) {
      let same = true;
      const checkLen = Math.min(64, found.bytes.byteLength);
      for (let i = 0; i < checkLen; i++) {
        if (found.bytes[i] !== this.mainRawBytes[i]) { same = false; break; }
      }
      if (same) return {handle: 1, error: null};
    }
    if (found.bytes.byteLength < 8 || found.bytes[0] !== 0x00 || found.bytes[1] !== 0x61 ||
        found.bytes[2] !== 0x73 || found.bytes[3] !== 0x6d) {
      return {handle: 0, error: `dlopen: '${name}': not a WebAssembly shared object`};
    }

    // Deduplicate by resolved canonical VFS path (e.g. "libfoo.so" vs "/lib/libfoo.so")
    const existingByPath = this.libsByPath.get(found.path);
    if (existingByPath !== undefined) {
      this.libsByName.set(name, existingByPath);
      const r = reuseHandle(existingByPath);
      if (r) return r;
    }

    // Break mutual NEEDED cycles (e.g. libA -> libB -> libA); deferredCalls resolves cross-calls.
    if (this.loadingPaths.has(found.path)) {
      return {handle: 1, error: null, cyclic: true};
    }

    let res, mod, dylinkInfo, memBase, tableBase, instance;
    const localGot = isGlobal ? null : {mem: new Map(), func: new Map()};
    const callerHandleBox = {handle: 0};
    const depHandles = [];
    this.loadingPaths.add(found.path);
    try {
      const fpBytes = this.fpEmulateFn(found.bytes);
      res = instrumentNativeWasm(fpBytes, {extended: true});
      mod = new WebAssembly.Module(res.bytes);
      dylinkInfo = parseDylinkSection(mod) || {memSize: 0, memAlign: 0, tableSize: 0, tableAlign: 0, needed: []};

      // Recursively instantiate transitive NEEDED dependencies BEFORE running any constructors
      // so cyclic dependencies have all exports registered before ctors execute.
      for (const dep of dylinkInfo.needed) {
        const depRes = this.loadLibrary(dep, flags | 0x100, false, pendingCtors);
        if (!depRes.handle) {
          for (const dh of depHandles) this.closeLibrary(dh);
          return depRes;
        }
        if (!depRes.cyclic) depHandles.push(depRes.handle);
      }

      memBase = this.allocPages(dylinkInfo.memSize, dylinkInfo.memAlign);
      tableBase = this.allocTable(dylinkInfo.tableSize);
      const imports = this.buildImports(mod, memBase, tableBase, res.dynamicAsyncBase, isGlobal, localGot, callerHandleBox);
      instance = new WebAssembly.Instance(mod, imports);
    } catch (e) {
      for (const dh of depHandles) this.closeLibrary(dh);
      return {handle: 0, error: `dlopen: '${name}': ${e?.message || e}`};
    } finally {
      this.loadingPaths.delete(found.path);
    }

    const expMap = this.registerExports(instance, memBase, isGlobal);
    this.#patchLocalGot(localGot, expMap);
    pendingCtors.push(instance);

    const handle = this.nextHandle++;
    callerHandleBox.handle = handle;
    const record = {
      handle,
      name,
      path: found.path,
      mod,
      instance,
      memBase,
      memSize: dylinkInfo.memSize,
      tableBase,
      tableSize: dylinkInfo.tableSize,
      exports: expMap,
      refCount: 1,
      dylinkInfo,
      depHandles,
      dynamicAsyncBase: res.dynamicAsyncBase,
      isGlobal,
      usedLocalGot: !isGlobal,
    };
    this.libs.set(handle, record);
    this.libsByName.set(name, handle);
    this.libsByPath.set(found.path, handle);

    if (isTopLevel && runCtors) {
      try {
        // Pass 1: apply ALL data relocations before ANY constructor runs (handles cyclic .so refs).
        for (const inst of pendingCtors) {
          if (typeof inst.exports.__wasm_apply_data_relocs === 'function') {
            inst.exports.__wasm_apply_data_relocs();
          }
        }
        // Pass 2: run constructors in dependency-first order.
        for (const inst of pendingCtors) {
          if (typeof inst.exports.__wasm_call_ctors === 'function') {
            inst.exports.__wasm_call_ctors();
          }
        }
      } catch (e) {
        if (isEnd(e)) throw e;
        const isWasmExc = typeof WebAssembly.Exception === 'function' && e instanceof WebAssembly.Exception;
        this.closeLibrary(handle, isWasmExc);
        if (isWasmExc) throw e;
        return {handle: 0, error: `dlopen: '${name}' init failed: ${e?.message || e}`};
      }
    }
    return {handle, error: null};
  }

  resolveSymbol(handle, name) {
    let sym = null;
    if (handle === 0 || handle === 1) { // RTLD_DEFAULT / dlopen(NULL)
      sym = this.symbols.get(name) || null;
    } else if (handle === 0xffffffff) { // RTLD_NEXT: next global definition strictly after caller object
      const caller = this.currentDlsymCaller || 1;
      if (caller === 1) {
        // Called from main executable: search global loaded libraries in load order, skipping main's own definition.
        for (const lib of this.libs.values()) {
          if (!lib.isGlobal) continue;
          const cand = lib.exports.get(name);
          if (cand) { sym = cand; break; }
        }
      } else {
        // Called from a shared library: search global libraries loaded strictly AFTER caller.
        let passedCaller = false;
        for (const lib of this.libs.values()) {
          if (lib.handle === caller) { passedCaller = true; continue; }
          if (!passedCaller || !lib.isGlobal) continue;
          const cand = lib.exports.get(name);
          if (cand) { sym = cand; break; }
        }
      }
    } else {
      const root = this.libs.get(handle);
      if (!root) return {addr: 0, error: `dlsym: invalid handle ${handle}`};
      const queue = [root];
      const visited = new Set([handle]);
      while (queue.length > 0 && !sym) {
        const cur = queue.shift();
        sym = cur.exports.get(name) || null;
        if (!sym && cur.depHandles) {
          for (const dh of cur.depHandles) {
            if (!visited.has(dh)) {
              visited.add(dh);
              const dep = this.libs.get(dh);
              if (dep) queue.push(dep);
            }
          }
        }
      }
    }
    if (!sym) {
      return {addr: 0, error: `dlsym: undefined symbol '${name}'`};
    }
    if (sym.kind === 'function') {
      const idx = this.#ensureTableSlot(name, sym);
      return {addr: idx, error: null};
    }
    return {addr: sym.addr >>> 0, error: null};
  }

  closeLibrary(handle, preserveTable = false) {
    if (handle === 1) return 0; // dlopen(NULL) main program handle
    const lib = this.libs.get(handle);
    if (!lib) return -1;
    lib.refCount--;
    if (lib.refCount <= 0) {
      this.libs.delete(handle);
      for (const [k, h] of this.libsByName.entries()) {
        if (h === handle) this.libsByName.delete(k);
      }
      this.libsByPath.delete(lib.path);
      for (const [symName, sym] of lib.exports.entries()) {
        if (this.symbols.get(symName) === sym) {
          this.symbols.delete(symName);
          // Fallback to another surviving RTLD_GLOBAL library exporting the same symbol, if any.
          let fallback = null;
          for (const other of this.libs.values()) {
            if (other.isGlobal && other.exports.has(symName)) {
              fallback = other.exports.get(symName);
              break;
            }
          }
          if (fallback) {
            this.symbols.set(symName, fallback);
            const def = this.deferredCalls.get(symName);
            if (def && fallback.kind === 'function') def.target = fallback.fn;
            const gm = this.gotMem.get(symName);
            if (gm && fallback.kind === 'memory') gm.value = fallback.addr;
            const gf = this.gotFunc.get(symName);
            if (gf && fallback.kind === 'function') gf.value = this.#ensureTableSlot(symName, fallback);
          } else if (preserveTable) {
            // Detach from maps without mutating the dying globals so a throwing ctor's C++ catch/dtor still runs!
            this.deferredCalls.delete(symName);
            this.gotMem.delete(symName);
            this.gotFunc.delete(symName);
          } else {
            const def = this.deferredCalls.get(symName);
            if (def && def.target === sym.fn) def.target = null;
            const gm = this.gotMem.get(symName);
            if (gm && sym.kind === 'memory' && (gm.value >>> 0) === sym.addr) gm.value = 0;
            const gf = this.gotFunc.get(symName);
            if (gf && sym.kind === 'function' && (gf.value >>> 0) === sym.tableIdx) gf.value = 0;
          }
        }
        if (!preserveTable && sym.kind === 'function' && sym.tableIdx >= 16 && sym.tableIdx < this.table.length) {
          this.table.set(sym.tableIdx, null);
        }
      }
      if (!preserveTable && lib.tableBase >= 16 && lib.tableSize > 0) {
        const end = Math.min(lib.tableBase + lib.tableSize, this.table.length);
        for (let idx = lib.tableBase; idx < end; ++idx) this.table.set(idx, null);
      }
      if (lib.depHandles) {
        for (const dh of lib.depHandles) this.closeLibrary(dh, preserveTable);
      }
    }
    return 0;
  }

  // Clone entire dynamic linking state (main + all loaded .so instances) for fork() child.
  // Supports both PIC main executables (importing env.memory) and static executables (exporting memory).
  // Caller copies parent memory bytes AFTER instantiation so active data segments do not
  // overwrite mutated parent globals/heap/async_stack.
  cloneForFork({parentMemBytes, childAsyncGlobal, childSyscallFn, childReadFileFn}) {
    const parentPages = Math.max(1, parentMemBytes >>> 16);
    let childMem, childTable, childSp, childMainInst;

    const child = new WasmDylinkContext({
      memory: null,
      table: null,
      stackPointer: null,
      asyncGlobal: childAsyncGlobal,
      syscallFn: childSyscallFn,
      readFileFn: childReadFileFn,
      fpEmulateFn: this.fpEmulateFn,
    });
    child.nextHandle = this.nextHandle;
    child.isPicMain = this.isPicMain;
    child.seedSearchPaths = [...this.seedSearchPaths];
    if (this.extraSearchPaths !== null) child.extraSearchPaths = [...this.extraSearchPaths];

    if (this.isPicMain) {
      childMem = new WebAssembly.Memory({initial: parentPages});
      childTable = new WebAssembly.Table({
        initial: Math.max(this.table.length, 1),
        element: 'anyfunc',
      });
      childSp = new WebAssembly.Global(
        {value: 'i32', mutable: true},
        this.stackPointer ? this.stackPointer.value : 0,
      );
      child.memory = childMem;
      child.table = childTable;
      child.stackPointer = childSp;

      const mainImports = child.buildImports(
        this.mainModule, this.mainMemBase, this.mainTableBase, this.mainDynamicAsyncBase,
      );
      childMainInst = new WebAssembly.Instance(this.mainModule, mainImports);
    } else {
      // Static main module defines and exports its own memory and __indirect_function_table.
      const vmiaImports = {
        syscall: (nr, a0, a1, a2, a3, a4, a5) => childSyscallFn(nr, a0, a1, a2, a3, a4, a5, false),
        syscall_noblock: (nr, a0, a1, a2, a3, a4, a5) => childSyscallFn(nr, a0, a1, a2, a3, a4, a5, true),
      };
      if (this.mainDynamicAsyncBase && childAsyncGlobal) {
        vmiaImports.__async_base = childAsyncGlobal;
      }
      childMainInst = new WebAssembly.Instance(this.mainModule, {vmia: vmiaImports});
      childMem = childMainInst.exports.memory;
      const needPages = parentPages - (childMem.buffer.byteLength >>> 16);
      if (needPages > 0) childMem.grow(needPages);
      childTable = childMainInst.exports.__indirect_function_table instanceof WebAssembly.Table
        ? childMainInst.exports.__indirect_function_table
        : new WebAssembly.Table({initial: Math.max(this.table.length, 1), element: 'anyfunc'});
      if (childTable.length < this.table.length) {
        childTable.grow(this.table.length - childTable.length);
      }
      childSp = childMainInst.exports.__stack_pointer instanceof WebAssembly.Global
        ? childMainInst.exports.__stack_pointer
        : new WebAssembly.Global({value: 'i32', mutable: true}, this.stackPointer ? this.stackPointer.value : 0);
      if (this.stackPointer && childSp === childMainInst.exports.__stack_pointer) {
        try { childSp.value = this.stackPointer.value; } catch {}
      }
      child.memory = childMem;
      child.table = childTable;
      child.stackPointer = childSp;
    }

    child.mainModule = this.mainModule;
    child.mainInstance = childMainInst;
    if (this.mainInstance?.exports?.__tls_base instanceof WebAssembly.Global &&
        childMainInst.exports.__tls_base instanceof WebAssembly.Global) {
      try { childMainInst.exports.__tls_base.value = this.mainInstance.exports.__tls_base.value; } catch {}
    }
    child.mainMemBase = this.mainMemBase;
    child.mainMemSize = this.mainMemSize;
    child.mainTableBase = this.mainTableBase;
    child.mainTableSize = this.mainTableSize;
    child.mainPath = this.mainPath;
    child.mainDynamicAsyncBase = this.mainDynamicAsyncBase;
    const childMainExports = child.registerExports(childMainInst, this.mainMemBase, true);

    // Map each parent symbol object -> corresponding child symbol object so fork preserves
    // exact symbol ownership even after RTLD_LOCAL->RTLD_GLOBAL promotion or dlclose fallback.
    const symMap = new Map();
    for (const [name, pSym] of this.mainExports.entries()) {
      const cSym = childMainExports.get(name);
      if (cSym) symMap.set(pSym, cSym);
    }

    // 2. Re-instantiate every loaded .so in original load order at identical memBase/tableBase.
    // Pass isGlobal = false to registerExports so step 2 never grows child.table or mis-binds
    // direct env imports when an RTLD_LOCAL lib was later promoted to RTLD_GLOBAL.
    const childLocalGots = [];
    for (const [handle, lib] of this.libs.entries()) {
      const useLocal = lib.usedLocalGot !== undefined ? lib.usedLocalGot : !lib.isGlobal;
      const cLocalGot = useLocal ? {mem: new Map(), func: new Map()} : null;
      const imports = child.buildImports(
        lib.mod, lib.memBase, lib.tableBase, lib.dynamicAsyncBase, !useLocal, cLocalGot, {handle},
      );
      const inst = new WebAssembly.Instance(lib.mod, imports);
      const expMap = child.registerExports(inst, lib.memBase, false);
      if (cLocalGot) childLocalGots.push({localGot: cLocalGot, expMap});
      for (const [name, pSym] of lib.exports.entries()) {
        const cSym = expMap.get(name);
        if (cSym) symMap.set(pSym, cSym);
      }
      child.libs.set(handle, {
        ...lib,
        instance: inst,
        exports: expMap,
      });
      child.libsByName.set(lib.name, handle);
      child.libsByPath.set(lib.path, handle);
    }
    for (const [alias, handle] of this.libsByName.entries()) {
      if (child.libs.has(handle)) child.libsByName.set(alias, handle);
    }

    // 3. Mirror exact table slots from parent symbols -> child symbols (global + RTLD_LOCAL),
    // then reconstruct child.symbols / GOT / deferredCalls directly from parent this.symbols.
    for (const [pSym, cSym] of symMap.entries()) {
      if (pSym.kind === 'function' && cSym.kind === 'function' && pSym.tableIdx >= 16) {
        if (child.table.length <= pSym.tableIdx) {
          child.table.grow(pSym.tableIdx - child.table.length + 1);
        }
        child.table.set(pSym.tableIdx, cSym.fn);
        cSym.tableIdx = pSym.tableIdx;
      }
    }
    for (const {localGot, expMap} of childLocalGots) {
      child.#patchLocalGot(localGot, expMap);
    }
    child.symbols.clear();
    for (const [name, pSym] of this.symbols.entries()) {
      const cSym = symMap.get(pSym);
      if (!cSym) continue;
      child.symbols.set(name, cSym);
      if (cSym.kind === 'function') {
        const def = child.deferredCalls.get(name);
        if (def) def.target = cSym.fn;
        const gf = child.gotFunc.get(name);
        if (gf && cSym.tableIdx >= 16) gf.value = cSym.tableIdx;
      } else if (cSym.kind === 'memory') {
        const gm = child.gotMem.get(name);
        if (gm) gm.value = cSym.addr;
      }
    }

    return {child, childMainInst, childMemory: childMem};
  }

  #getMainPath() {
    if (this.mainPath) return this.mainPath;
    const raw = this.readFileFn?.('/proc/self/cmdline');
    if (raw && raw.length > 0) {
      let end = 0;
      while (end < raw.length && raw[end] !== 0) end++;
      if (end > 0) {
        this.mainPath = new TextDecoder().decode(raw.subarray(0, end));
        return this.mainPath;
      }
    }
    return '/proc/self/exe';
  }

  // Reverse-lookup a function table index or linear-memory data address to owning module & symbol.
  // Returns { fname, fbase, sname, saddr } or null.
  dladdr(rawAddr) {
    const addr = rawAddr >>> 0;
    if (!addr) return null;

    // 1. Check function pointer (table index) if within __indirect_function_table bounds.
    if (this.table && addr < this.table.length) {
      let fn = null;
      try { fn = this.table.get(addr); } catch {}
      if (fn) {
        // 1a. Exact match against loaded shared libraries (by tableIdx or function identity)
        for (const lib of this.libs.values()) {
          for (const [name, sym] of lib.exports.entries()) {
            if (sym.kind === 'function' && (sym.tableIdx === addr || sym.fn === fn)) {
              return {fname: lib.path, fbase: lib.memBase >>> 0, sname: name, saddr: addr};
            }
          }
          if (lib.tableSize > 0 && addr >= lib.tableBase && addr < lib.tableBase + lib.tableSize) {
            return {fname: lib.path, fbase: lib.memBase >>> 0, sname: null, saddr: 0};
          }
        }
        // 1b. Match against main executable exports or main table range
        for (const [name, sym] of this.mainExports.entries()) {
          if (sym.kind === 'function' && (sym.tableIdx === addr || sym.fn === fn)) {
            return {fname: this.#getMainPath(), fbase: this.mainMemBase >>> 0, sname: name, saddr: addr};
          }
        }
        return {fname: this.#getMainPath(), fbase: this.mainMemBase >>> 0, sname: null, saddr: 0};
      }
    }

    // 2. Linear-memory data address: check loaded shared libraries' [memBase, memBase + memSize)
    for (const lib of this.libs.values()) {
      for (const [name, sym] of lib.exports.entries()) {
        if (sym.kind === 'memory' && sym.addr === addr) {
          return {fname: lib.path, fbase: lib.memBase >>> 0, sname: name, saddr: sym.addr >>> 0};
        }
      }
      if (lib.memSize > 0 && addr >= lib.memBase && addr < lib.memBase + lib.memSize) {
        return {fname: lib.path, fbase: lib.memBase >>> 0, sname: null, saddr: 0};
      }
    }

    // 3. Linear-memory data address in main executable
    for (const [name, sym] of this.mainExports.entries()) {
      if (sym.kind === 'memory' && sym.addr === addr) {
        return {fname: this.#getMainPath(), fbase: this.mainMemBase >>> 0, sname: name, saddr: sym.addr >>> 0};
      }
    }
    if (this.mainMemSize > 0 && addr >= this.mainMemBase && addr < this.mainMemBase + this.mainMemSize) {
      return {fname: this.#getMainPath(), fbase: this.mainMemBase >>> 0, sname: null, saddr: 0};
    }
    return null;
  }

  // Serialize dynamic linker metadata for VMIAWASM v3 snapshots (PIC main + loaded .so modules).
  exportSnapshotMeta(tlsBase = 0) {
    const symOwner = new Map();
    const mainSymTableSlots = [];
    for (const [name, sym] of this.mainExports.entries()) {
      symOwner.set(sym, 1);
      if (sym.kind === 'function' && sym.tableIdx >= 16) {
        mainSymTableSlots.push([name, sym.tableIdx]);
      }
    }

    const libs = [];
    for (const [handle, lib] of this.libs.entries()) {
      const aliases = [];
      for (const [alias, h] of this.libsByName.entries()) {
        if (h === handle) aliases.push(alias);
      }
      const symTableSlots = [];
      for (const [name, sym] of lib.exports.entries()) {
        symOwner.set(sym, handle);
        if (sym.kind === 'function' && sym.tableIdx >= 16) {
          symTableSlots.push([name, sym.tableIdx]);
        }
      }
      libs.push({
        handle,
        name: lib.name,
        path: lib.path,
        memBase: lib.memBase >>> 0,
        memSize: lib.memSize >>> 0,
        tableBase: lib.tableBase >>> 0,
        tableSize: lib.tableSize >>> 0,
        refCount: lib.refCount,
        isGlobal: !!lib.isGlobal,
        usedLocalGot: lib.usedLocalGot !== undefined ? !!lib.usedLocalGot : !lib.isGlobal,
        depHandles: Array.isArray(lib.depHandles) ? [...lib.depHandles] : [],
        aliases,
        symTableSlots,
      });
    }

    const globalSymbols = [];
    for (const [name, sym] of this.symbols.entries()) {
      const owner = symOwner.get(sym);
      if (owner !== undefined) globalSymbols.push([name, owner]);
    }

    return {
      mainMemBase: this.mainMemBase >>> 0,
      mainMemSize: this.mainMemSize >>> 0,
      mainTableBase: this.mainTableBase >>> 0,
      mainTableSize: this.mainTableSize >>> 0,
      mainPath: this.mainPath || null,
      tableLength: this.table ? this.table.length : 0,
      nextHandle: this.nextHandle,
      tlsBase: tlsBase >>> 0,
      seedSearchPaths: [...this.seedSearchPaths],
      extraSearchPaths: this.extraSearchPaths !== null ? [...this.extraSearchPaths] : null,
      libs,
      mainSymTableSlots,
      globalSymbols,
    };
  }

  // Re-instantiate PIC main (if needed) and all loaded .so modules from VMIAWASM v3 snapshot metadata
  // at their exact original memBase / tableBase without running relocs or ctors.
  // Caller MUST restore linear memory pages AFTER this returns so active data segments do not
  // overwrite mutated snapshot memory!
  restoreFromSnapshot(meta, mainMod, isPicMain, dynamicAsyncBase) {
    this.nextHandle = meta.nextHandle || 2;
    this.isPicMain = !!isPicMain;
    this.mainMemBase = meta.mainMemBase >>> 0;
    this.mainMemSize = meta.mainMemSize >>> 0;
    this.mainTableBase = meta.mainTableBase >>> 0;
    this.mainTableSize = meta.mainTableSize >>> 0;
    this.mainPath = meta.mainPath || null;
    this.mainDynamicAsyncBase = !!dynamicAsyncBase;
    if (Array.isArray(meta.seedSearchPaths)) this.seedSearchPaths = [...meta.seedSearchPaths];
    if (Array.isArray(meta.extraSearchPaths)) this.extraSearchPaths = [...meta.extraSearchPaths];

    if (this.table && meta.tableLength > this.table.length) {
      this.table.grow(meta.tableLength - this.table.length);
    }

    // 1. Pre-load all .so bytes from VFS before instantiating (so any scratch grow happens cleanly)
    const libBlobs = [];
    for (const libMeta of (meta.libs || [])) {
      let bytes = this.readFileFn(libMeta.path);
      if (!bytes) {
        const found = this.resolveLibraryBytes(libMeta.name);
        if (found) bytes = found.bytes;
      }
      if (!bytes) {
        throw new Error(`native wasm snapshot restore: missing shared library '${libMeta.path}'`);
      }
      libBlobs.push({libMeta, bytes});
    }

    // 2. Instantiate PIC main at original memBase/tableBase if not already instantiated
    if (isPicMain) {
      const mainImports = this.buildImports(
        mainMod, this.mainMemBase, this.mainTableBase, this.mainDynamicAsyncBase, true,
      );
      this.mainModule = mainMod;
      this.mainInstance = new WebAssembly.Instance(mainMod, mainImports);
      this.registerExports(this.mainInstance, this.mainMemBase, true);
    }

    // 3. Re-instantiate every loaded .so in original load order at exact memBase/tableBase
    const localGots = [];
    for (const {libMeta, bytes} of libBlobs) {
      const fpBytes = this.fpEmulateFn(bytes);
      const res = instrumentNativeWasm(fpBytes, {extended: true});
      const mod = new WebAssembly.Module(res.bytes);
      const dylinkInfo = parseDylinkSection(mod) || {
        memSize: libMeta.memSize, memAlign: 0, tableSize: libMeta.tableSize, tableAlign: 0, needed: [],
      };
      const useLocal = !!libMeta.usedLocalGot;
      const localGot = useLocal ? {mem: new Map(), func: new Map()} : null;
      const imports = this.buildImports(
        mod, libMeta.memBase, libMeta.tableBase, res.dynamicAsyncBase, !useLocal, localGot, {handle: libMeta.handle},
      );
      const inst = new WebAssembly.Instance(mod, imports);
      const expMap = this.registerExports(inst, libMeta.memBase, false);
      if (localGot) localGots.push({localGot, expMap});

      for (const [symName, slotIdx] of (libMeta.symTableSlots || [])) {
        const sym = expMap.get(symName);
        if (sym && sym.kind === 'function' && slotIdx >= 16) {
          if (this.table.length <= slotIdx) this.table.grow(slotIdx - this.table.length + 1);
          this.table.set(slotIdx, sym.fn);
          sym.tableIdx = slotIdx;
        }
      }

      this.libs.set(libMeta.handle, {
        handle: libMeta.handle,
        name: libMeta.name,
        path: libMeta.path,
        mod,
        instance: inst,
        memBase: libMeta.memBase,
        memSize: libMeta.memSize,
        tableBase: libMeta.tableBase,
        tableSize: libMeta.tableSize,
        exports: expMap,
        refCount: libMeta.refCount || 1,
        dylinkInfo,
        depHandles: libMeta.depHandles || [],
        dynamicAsyncBase: res.dynamicAsyncBase,
        isGlobal: !!libMeta.isGlobal,
        usedLocalGot: useLocal,
      });
      this.libsByName.set(libMeta.name, libMeta.handle);
      for (const alias of (libMeta.aliases || [])) {
        this.libsByName.set(alias, libMeta.handle);
      }
      this.libsByPath.set(libMeta.path, libMeta.handle);
    }

    // 4. Restore main exported function table slots & patch local GOTs
    for (const [symName, slotIdx] of (meta.mainSymTableSlots || [])) {
      const sym = this.mainExports.get(symName);
      if (sym && sym.kind === 'function' && slotIdx >= 16) {
        if (this.table.length <= slotIdx) this.table.grow(slotIdx - this.table.length + 1);
        this.table.set(slotIdx, sym.fn);
        sym.tableIdx = slotIdx;
      }
    }
    for (const {localGot, expMap} of localGots) {
      this.#patchLocalGot(localGot, expMap);
    }

    // 5. Reconstruct exact global symbol table, GOT.mem, GOT.func, and deferredCalls
    this.symbols.clear();
    for (const [symName, ownerHandle] of (meta.globalSymbols || [])) {
      const sym = ownerHandle === 1
        ? this.mainExports.get(symName)
        : this.libs.get(ownerHandle)?.exports.get(symName);
      if (!sym) continue;
      this.symbols.set(symName, sym);
      if (sym.kind === 'function') {
        const def = this.deferredCalls.get(symName);
        if (def) def.target = sym.fn;
        const gf = this.gotFunc.get(symName);
        if (gf && sym.tableIdx >= 16) gf.value = sym.tableIdx;
      } else if (sym.kind === 'memory') {
        const gm = this.gotMem.get(symName);
        if (gm) gm.value = sym.addr;
      }
    }

    return this.mainInstance;
  }
}
