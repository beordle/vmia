// Dynamic linker (dylink.0 + dlopen/dlsym/dlclose) for VMIA native wasm32 guests.
//
// Implements LLVM's WebAssembly dynamic linking ABI (dylink.0 custom section,
// GOT.mem / GOT.func globals, shared WebAssembly.Memory & WebAssembly.Table)
// without WASI or Emscripten JS glue. Keeps cross-instance calls as ordinary
// call / call_indirect (no return_call_indirect) for iOS Safari/WKWebView safety.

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
    let subSize;
    [subSize, off] = readULEB(bytes, off);
    const end = off + subSize;
    if (subType === 1) { // WASM_DYLINK_MEM_INFO
      [info.memSize, off] = readULEB(bytes, off);
      [info.memAlign, off] = readULEB(bytes, off);
      [info.tableSize, off] = readULEB(bytes, off);
      [info.tableAlign, off] = readULEB(bytes, off);
    } else if (subType === 2) { // WASM_DYLINK_NEEDED
      let count;
      [count, off] = readULEB(bytes, off);
      const dec = new TextDecoder();
      for (let i = 0; i < count && off < end; i++) {
        let len;
        [len, off] = readULEB(bytes, off);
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

const DEFAULT_SEARCH_PATHS = ['/lib', '/usr/lib', '/usr/local/lib', '.'];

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
    this.nextHandle = 2;
    this.mainInstance = null;
    this.mainModule = null;
    this.mainMemBase = 0;
    this.mainTableBase = 0;
    this.mainDynamicAsyncBase = false;
    this.extraSearchPaths = null; // lazily parsed from /proc/self/environ + run -e LD_LIBRARY_PATH
    this.seedSearchPaths = [];
    this.cppExceptionTag = typeof WebAssembly.Tag === 'function'
      ? new WebAssembly.Tag({parameters: ['i32']})
      : null;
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
    if (sym.tableIdx !== undefined && sym.tableIdx > 0) return sym.tableIdx;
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
      }
    }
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
    const base = this.table.length;
    if (tableSize > 0) this.table.grow(tableSize);
    return base;
  }

  buildImports(mod, memBase, tableBase, dynamicAsyncBase) {
    const vmiaImports = {
      syscall: (nr, a0, a1, a2, a3, a4, a5) =>
        this.syscallFn(nr, a0, a1, a2, a3, a4, a5),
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

    for (const imp of WebAssembly.Module.imports(mod)) {
      if (imp.module === 'vmia') continue;
      if (imp.module === 'GOT.mem') {
        gotMemImports[imp.name] = this.#getGotMem(imp.name);
      } else if (imp.module === 'GOT.func') {
        gotFuncImports[imp.name] = this.#getGotFunc(imp.name);
      } else if (imp.module === 'env') {
        if (Object.prototype.hasOwnProperty.call(envImports, imp.name)) continue;
        if (imp.kind === 'function') {
          const sym = this.symbols.get(imp.name);
          if (sym && sym.kind === 'function') {
            envImports[imp.name] = sym.fn;
          } else {
            envImports[imp.name] = this.#getDeferredFn(imp.name);
          }
        } else if (imp.kind === 'global') {
          envImports[imp.name] = this.#getGotMem(imp.name);
        } else if (imp.kind === 'tag') {
          if (imp.name === '__cpp_exception' && this.cppExceptionTag) {
            envImports[imp.name] = this.cppExceptionTag;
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
      const bytes = this.readFileFn(name);
      if (bytes) return {path: name, bytes};
      return null;
    }
    for (const dir of this.#getSearchPaths()) {
      const full = dir === '.' ? name : `${dir}/${name}`;
      const bytes = this.readFileFn(full);
      if (bytes) return {path: full, bytes};
    }
    return null;
  }

  loadLibrary(name, flags = 0x102 /* RTLD_NOW | RTLD_GLOBAL */, runCtors = true) {
    const isGlobal = (flags & 0x100) !== 0;
    const existingHandle = this.libsByName.get(name);
    if (existingHandle !== undefined) {
      const lib = this.libs.get(existingHandle);
      if (lib) {
        lib.refCount++;
        if (isGlobal && !lib.isGlobal) {
          lib.isGlobal = true;
          this.#promoteToGlobal(lib.exports);
        }
        return {handle: existingHandle, error: null};
      }
    }

    const found = this.resolveLibraryBytes(name);
    if (!found) {
      return {handle: 0, error: `dlopen: cannot open shared object '${name}': No such file`};
    }

    const fpBytes = this.fpEmulateFn(found.bytes);
    const res = instrumentNativeWasm(fpBytes);
    const mod = new WebAssembly.Module(res.bytes);
    const dylinkInfo = parseDylinkSection(mod) || {memSize: 0, memAlign: 0, tableSize: 0, tableAlign: 0, needed: []};

    // Recursively load transitive NEEDED dependencies first
    for (const dep of dylinkInfo.needed) {
      const depRes = this.loadLibrary(dep, flags | 0x100, runCtors);
      if (!depRes.handle) return depRes;
    }

    const memBase = this.allocPages(dylinkInfo.memSize, dylinkInfo.memAlign);
    const tableBase = this.allocTable(dylinkInfo.tableSize);
    const imports = this.buildImports(mod, memBase, tableBase, res.dynamicAsyncBase);
    const instance = new WebAssembly.Instance(mod, imports);

    const expMap = this.registerExports(instance, memBase, isGlobal);

    if (runCtors) {
      if (typeof instance.exports.__wasm_apply_data_relocs === 'function') {
        instance.exports.__wasm_apply_data_relocs();
      }
      if (typeof instance.exports.__wasm_call_ctors === 'function') {
        instance.exports.__wasm_call_ctors();
      }
    }

    const handle = this.nextHandle++;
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
      dynamicAsyncBase: res.dynamicAsyncBase,
      isGlobal,
    };
    this.libs.set(handle, record);
    this.libsByName.set(name, handle);
    return {handle, error: null};
  }

  resolveSymbol(handle, name) {
    let sym = null;
    if (handle === 0 || handle === 1 || handle === 0xffffffff) { // RTLD_DEFAULT / dlopen(NULL) / RTLD_NEXT
      sym = this.symbols.get(name) || null;
    } else {
      const lib = this.libs.get(handle);
      if (!lib) return {addr: 0, error: `dlsym: invalid handle ${handle}`};
      sym = lib.exports.get(name) || null;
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

  closeLibrary(handle) {
    if (handle === 1) return 0; // dlopen(NULL) main program handle
    const lib = this.libs.get(handle);
    if (!lib) return -1;
    lib.refCount--;
    if (lib.refCount <= 0) {
      for (const [symName, sym] of lib.exports.entries()) {
        if (this.symbols.get(symName) === sym) {
          this.symbols.delete(symName);
          const def = this.deferredCalls.get(symName);
          if (def && def.target === sym.fn) def.target = null;
        }
      }
      this.libs.delete(handle);
      this.libsByName.delete(lib.name);
    }
    return 0;
  }

  // Clone entire dynamic linking state (main + all loaded .so instances) for fork() child.
  // Caller copies parent memory bytes AFTER instantiation so active data segments do not
  // overwrite mutated parent globals/heap/async_stack.
  cloneForFork({childMemory, childAsyncGlobal, childSyscallFn, childReadFileFn}) {
    const childTable = new WebAssembly.Table({
      initial: Math.max(this.table.length, 1),
      element: 'anyfunc',
    });
    const childSp = new WebAssembly.Global(
      {value: 'i32', mutable: true},
      this.stackPointer ? this.stackPointer.value : 0,
    );
    const child = new WasmDylinkContext({
      memory: childMemory,
      table: childTable,
      stackPointer: childSp,
      asyncGlobal: childAsyncGlobal,
      syscallFn: childSyscallFn,
      readFileFn: childReadFileFn,
      fpEmulateFn: this.fpEmulateFn,
    });
    child.nextHandle = this.nextHandle;

    // 1. Re-instantiate main module at identical memBase/tableBase
    const mainImports = child.buildImports(
      this.mainModule, this.mainMemBase, this.mainTableBase, this.mainDynamicAsyncBase,
    );
    const childMainInst = new WebAssembly.Instance(this.mainModule, mainImports);
    child.mainModule = this.mainModule;
    child.mainInstance = childMainInst;
    child.mainMemBase = this.mainMemBase;
    child.mainTableBase = this.mainTableBase;
    child.mainDynamicAsyncBase = this.mainDynamicAsyncBase;
    child.registerExports(childMainInst, this.mainMemBase, true);

    // 2. Re-instantiate every loaded .so in original load order at identical memBase/tableBase
    for (const [handle, lib] of this.libs.entries()) {
      const imports = child.buildImports(
        lib.mod, lib.memBase, lib.tableBase, lib.dynamicAsyncBase,
      );
      const inst = new WebAssembly.Instance(lib.mod, imports);
      const expMap = child.registerExports(inst, lib.memBase, lib.isGlobal);
      child.libs.set(handle, {
        ...lib,
        instance: inst,
        exports: expMap,
      });
      child.libsByName.set(lib.name, handle);
    }

    // 3. Mirror any dynamically allocated dlsym table slots so function pointers stay identical!
    for (const [name, sym] of this.symbols.entries()) {
      if (sym.kind === 'function' && sym.tableIdx !== undefined && sym.tableIdx > 0) {
        const cSym = child.symbols.get(name);
        if (cSym && cSym.kind === 'function') {
          if (child.table.length <= sym.tableIdx) {
            child.table.grow(sym.tableIdx - child.table.length + 1);
          }
          child.table.set(sym.tableIdx, cSym.fn);
          cSym.tableIdx = sym.tableIdx;
          const gf = child.gotFunc.get(name);
          if (gf) gf.value = sym.tableIdx;
        }
      }
    }

    return {child, childMainInst};
  }
}
