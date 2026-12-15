// Zero-AST streaming WebAssembly instrumenter for VMIA native WASM guests.
//
// Features:
//   - Optional Custom Section "vmia.meta" (magic "VMIA", flags, asyncBase, tainted func bitset):
//     if flags.NEEDS_ASYNC == 0, returns original bytes in 0ms (100% bypass).
//   - Streaming Code Section pass: untainted functions are copied verbatim via Uint8Array.set
//     without decoding a single instruction (zero AST).
//   - Tainted functions: single-pass linear rewriter with lightweight operand type-stack tracking
//     so arbitrary -O2/-O3 expressions with live stack values across suspendable calls are spilled
//     into locals and preserved across UNWIND/REWIND (fork & blocking syscalls).
//   - Dynamic async stack base via imported mutable i32 global `vmia.__async_base`, allocated at
//     runtime via `memory.grow(1)` so guests need no special linker --global-base flags!
//   - Full `br`, `br_if`, and `br_table` depth adjustment across inserted guard blocks.

const VALTYPE_I32 = 0x7f;
const VALTYPE_I64 = 0x7e;
const VALTYPE_F32 = 0x7d;
const VALTYPE_F64 = 0x7c;

function readUleb(buf, pos, end = buf.length) {
  let val = 0, shift = 0;
  for (let i = 0; i < 5; ++i) {
    if (pos >= end) throw new RangeError('wasm: truncated u32 LEB128');
    const b = buf[pos++];
    if (i === 4 && (b & 0xf0) !== 0) throw new RangeError('wasm: invalid u32 LEB128');
    val |= (b & 0x7f) << shift;
    if ((b & 0x80) === 0) return [val >>> 0, pos];
    shift += 7;
  }
  throw new RangeError('wasm: overlong u32 LEB128');
}

function readSleb(buf, pos, end = buf.length) {
  let val = 0, shift = 0, b = 0;
  for (let i = 0; i < 5; ++i) {
    if (pos >= end) throw new RangeError('wasm: truncated i32 LEB128');
    b = buf[pos++];
    if (i === 4 && ((b & 0x80) !== 0 || ((b & 0x78) !== 0x00 && (b & 0x78) !== 0x78))) {
      throw new RangeError('wasm: invalid i32 LEB128');
    }
    val |= (b & 0x7f) << shift;
    shift += 7;
    if ((b & 0x80) === 0) {
      if (shift < 32 && (b & 0x40)) val |= (~0 << shift);
      return [val, pos];
    }
  }
  throw new RangeError('wasm: overlong i32 LEB128');
}

function readSleb64Skip(buf, pos, end = buf.length) {
  for (let i = 0; i < 10; ++i) {
    if (pos >= end) throw new RangeError('wasm: truncated i64 LEB128');
    const b = buf[pos++];
    if ((b & 0x80) === 0) return pos;
  }
  throw new RangeError('wasm: overlong i64 LEB128');
}

function writeUleb(out, val) {
  val = val >>> 0;
  do {
    let b = val & 0x7f;
    val >>>= 7;
    if (val !== 0) b |= 0x80;
    out.push(b);
  } while (val !== 0);
}

function writeSleb(out, val) {
  let more = true;
  while (more) {
    let b = val & 0x7f;
    val >>= 7;
    if ((val === 0 && (b & 0x40) === 0) || (val === -1 && (b & 0x40) !== 0)) {
      more = false;
    } else {
      b |= 0x80;
    }
    out.push(b);
  }
}

function valSize(t) {
  return (t === VALTYPE_I64 || t === VALTYPE_F64) ? 8 : 4;
}

function emitConstZero(out, t) {
  if (t === VALTYPE_I32) { out.push(0x41, 0x00); }
  else if (t === VALTYPE_I64) { out.push(0x42, 0x00); }
  else if (t === VALTYPE_F32) { out.push(0x43, 0, 0, 0, 0); }
  else if (t === VALTYPE_F64) { out.push(0x44, 0, 0, 0, 0, 0, 0, 0, 0); }
}

function emitLoad(out, t, offset) {
  const op = t === VALTYPE_I32 ? 0x28 : t === VALTYPE_I64 ? 0x29 : t === VALTYPE_F32 ? 0x2a : 0x2b;
  const align = (t === VALTYPE_I64 || t === VALTYPE_F64) ? 3 : 2;
  out.push(op);
  writeUleb(out, align);
  writeUleb(out, offset);
}

function emitStore(out, t, offset) {
  const op = t === VALTYPE_I32 ? 0x36 : t === VALTYPE_I64 ? 0x37 : t === VALTYPE_F32 ? 0x38 : 0x39;
  const align = (t === VALTYPE_I64 || t === VALTYPE_F64) ? 3 : 2;
  out.push(op);
  writeUleb(out, align);
  writeUleb(out, offset);
}

function emitLocalGet(out, idx) { out.push(0x20); writeUleb(out, idx); }
function emitLocalSet(out, idx) { out.push(0x21); writeUleb(out, idx); }
function emitGlobalGet(out, idx) { out.push(0x23); writeUleb(out, idx); }
function emitI32Const(out, v) { out.push(0x41); writeSleb(out, v); }

// Step past one WASM instruction starting at `pos`, returning decoded metadata needed for
// linear type-stack tracking and call/branch rewriting.
function stepInstr(buf, pos, end = buf.length) {
  if (pos >= end) throw new RangeError('wasm: truncated instruction');
  const op = buf[pos++];
  let imm0 = -1, imm1 = -1, blockType = 0x40;
  switch (op) {
    case 0x00: case 0x01: case 0x05: case 0x0b: case 0x0f:
    case 0x1a: case 0x1b:
      break;
    case 0x02: case 0x03: case 0x04: { // block, loop, if: blocktype
      if (pos >= end) throw new RangeError('wasm: truncated blocktype');
      const bt = buf[pos];
      if (bt === 0x40 || bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c) {
        blockType = bt;
        pos++;
      } else {
        [blockType, pos] = readSleb(buf, pos, end);
      }
      break;
    }
    case 0x0c: case 0x0d: { [imm0, pos] = readUleb(buf, pos, end); break; }
    case 0x0e: { // br_table
      let n;
      [n, pos] = readUleb(buf, pos, end);
      if (n > 65536) throw new RangeError('wasm: br_table too large');
      for (let i = 0; i <= n; ++i) [, pos] = readUleb(buf, pos, end);
      break;
    }
    case 0x10: { [imm0, pos] = readUleb(buf, pos, end); break; }
    case 0x11: { [imm0, pos] = readUleb(buf, pos, end); [imm1, pos] = readUleb(buf, pos, end); break; }
    case 0x1c: {
      let n; [n, pos] = readUleb(buf, pos, end);
      if (n > end - pos) throw new RangeError('wasm: truncated select');
      imm0 = n ? buf[pos] : VALTYPE_I32; pos += n; break;
    }
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
    case 0x25: case 0x26: { [imm0, pos] = readUleb(buf, pos, end); break; }
    case 0x3f: case 0x40: { [imm0, pos] = readUleb(buf, pos, end); break; }
    case 0x41: { [, pos] = readSleb(buf, pos, end); break; }
    case 0x42: { pos = readSleb64Skip(buf, pos, end); break; }
    case 0x43: { if (end - pos < 4) throw new RangeError('wasm: truncated f32'); pos += 4; break; }
    case 0x44: { if (end - pos < 8) throw new RangeError('wasm: truncated f64'); pos += 8; break; }
    case 0xfc: {
      [imm0, pos] = readUleb(buf, pos, end);
      if (imm0 === 8 || imm0 === 10 || imm0 === 12 || imm0 === 14) {
        [, pos] = readUleb(buf, pos, end); [, pos] = readUleb(buf, pos, end);
      } else if (imm0 >= 9 && imm0 <= 17) {
        [, pos] = readUleb(buf, pos, end);
      }
      break;
    }
    case 0xfd: {
      [imm0, pos] = readUleb(buf, pos, end);
      if (imm0 <= 11 || (imm0 >= 84 && imm0 <= 91)) {
        [, pos] = readUleb(buf, pos, end); [, pos] = readUleb(buf, pos, end);
        if (imm0 >= 84 && imm0 <= 91) { if (pos >= end) throw new RangeError('wasm: truncated simd'); pos++; }
      } else if (imm0 === 12 || imm0 === 13) { if (end - pos < 16) throw new RangeError('wasm: truncated v128'); pos += 16; }
      else if (imm0 >= 21 && imm0 <= 34) { if (pos >= end) throw new RangeError('wasm: truncated lane'); pos++; }
      break;
    }
    default: {
      if (op >= 0x28 && op <= 0x3e) {
        [, pos] = readUleb(buf, pos, end);
        [, pos] = readUleb(buf, pos, end);
      }
      break;
    }
  }
  return {op, next: pos, imm0, imm1, blockType};
}

// Compute operand stack effect of a WASM MVP/bulk-memory instruction on `valStack`.
function applyStackEffect(op, imm0, valStack, localTypes, globalTypes, allFuncTypes, types) {
  const pop = (n = 1) => { for (let i = 0; i < n; ++i) valStack.pop(); };
  const push = t => valStack.push(t);
  switch (op) {
    case 0x00: case 0x0c: case 0x0e: case 0x0f: // unreachable, br, br_table, return
      return 'unreachable';
    case 0x01: break; // nop
    case 0x0d: pop(1); break; // br_if
    case 0x10: { // call
      const ft = allFuncTypes[imm0];
      pop(ft.params.length);
      for (const r of ft.results) push(r);
      break;
    }
    case 0x11: { // call_indirect
      const ft = types[imm0];
      pop(1 + ft.params.length);
      for (const r of ft.results) push(r);
      break;
    }
    case 0x1a: pop(1); break; // drop
    case 0x1b: { pop(1); const t = valStack.pop(); pop(1); push(t); break; } // select
    case 0x1c: { pop(3); push(imm0); break; } // select t*
    case 0x20: push(localTypes[imm0]); break; // local.get
    case 0x21: pop(1); break; // local.set
    case 0x22: break; // local.tee
    case 0x23: push(globalTypes[imm0]); break; // global.get
    case 0x24: pop(1); break; // global.set
    case 0x28: case 0x2c: case 0x2d: case 0x2e: case 0x2f: pop(1); push(VALTYPE_I32); break;
    case 0x29: case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: pop(1); push(VALTYPE_I64); break;
    case 0x2a: pop(1); push(VALTYPE_F32); break;
    case 0x2b: pop(1); push(VALTYPE_F64); break;
    case 0x36: case 0x37: case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e:
      pop(2); break;
    case 0x3f: push(VALTYPE_I32); break; // memory.size
    case 0x40: pop(1); push(VALTYPE_I32); break; // memory.grow
    case 0x41: push(VALTYPE_I32); break;
    case 0x42: push(VALTYPE_I64); break;
    case 0x43: push(VALTYPE_F32); break;
    case 0x44: push(VALTYPE_F64); break;
    case 0x45: case 0x50: pop(1); push(VALTYPE_I32); break; // eqz
    case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
    case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59: case 0x5a:
    case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0x60:
    case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66:
      pop(2); push(VALTYPE_I32); break;
    case 0x67: case 0x68: case 0x69: pop(1); push(VALTYPE_I32); break;
    case 0x6a: case 0x6b: case 0x6c: case 0x6d: case 0x6e: case 0x6f: case 0x70:
    case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
      pop(2); push(VALTYPE_I32); break;
    case 0x79: case 0x7a: case 0x7b: pop(1); push(VALTYPE_I64); break;
    case 0x7c: case 0x7d: case 0x7e: case 0x7f: case 0x80: case 0x81: case 0x82:
    case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8a:
      pop(2); push(VALTYPE_I64); break;
    case 0x8b: case 0x8c: case 0x8d: case 0x8e: case 0x8f: case 0x90: case 0x91:
      pop(1); push(VALTYPE_F32); break;
    case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: case 0x98:
      pop(2); push(VALTYPE_F32); break;
    case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
      pop(1); push(VALTYPE_F64); break;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6:
      pop(2); push(VALTYPE_F64); break;
    case 0xa7: case 0xa8: case 0xa9: case 0xaa: case 0xab: case 0xbc:
    case 0xc0: case 0xc1:
      pop(1); push(VALTYPE_I32); break;
    case 0xac: case 0xad: case 0xae: case 0xaf: case 0xb0: case 0xb1: case 0xbd:
    case 0xc2: case 0xc3: case 0xc4:
      pop(1); push(VALTYPE_I64); break;
    case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xbe:
      pop(1); push(VALTYPE_F32); break;
    case 0xb7: case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbf:
      pop(1); push(VALTYPE_F64); break;
    case 0xfc:
      if (imm0 <= 3) { pop(1); push(VALTYPE_I32); }
      else if (imm0 <= 7) { pop(1); push(VALTYPE_I64); }
      else if (imm0 === 8 || imm0 === 10 || imm0 === 11) { pop(3); }
      break;
  }
  return 'ok';
}

function parseSections(buf) {
  if (buf.length < 8 || buf[0] !== 0x00 || buf[1] !== 0x61 || buf[2] !== 0x73 || buf[3] !== 0x6d ||
      buf[4] !== 0x01 || buf[5] !== 0x00 || buf[6] !== 0x00 || buf[7] !== 0x00) {
    throw new RangeError('wasm: invalid header');
  }
  const sections = [];
  let pos = 8;
  let lastSecId = 0;
  while (pos < buf.length) {
    const start = pos;
    const id = buf[pos++];
    let size;
    [size, pos] = readUleb(buf, pos, buf.length);
    if (id !== 0) {
      if (id > 12) throw new RangeError('wasm: invalid section id');
      if (id !== 12) {
        if (id <= lastSecId) throw new RangeError('wasm: out-of-order or duplicate section');
        lastSecId = id;
      }
    }
    if (size > buf.length - pos) throw new RangeError('wasm: truncated section');
    sections.push({id, start, dataStart: pos, dataEnd: pos + size, end: pos + size});
    pos += size;
  }
  return sections;
}

// Rewrite a single tainted function body with operand stack spill support for -O2/-O3 code.
function rewriteFunctionBody(
  buf, bodyStart, bodyEnd, funcType, allFuncTypes, types, globalTypes, taintedSet, syscallFuncIdx, asyncGlobalIdx,
) {
  let pos = bodyStart;
  let localDeclCount;
  [localDeclCount, pos] = readUleb(buf, pos, bodyEnd);
  if (localDeclCount > 65536) throw new RangeError('wasm: too many local declarations');
  const origLocals = [];
  const allLocalTypes = [...funcType.params];
  for (let i = 0; i < localDeclCount; ++i) {
    let cnt; [cnt, pos] = readUleb(buf, pos, bodyEnd);
    if (pos >= bodyEnd) throw new RangeError('wasm: truncated local decl');
    const t = buf[pos++];
    if (t !== VALTYPE_I32 && t !== VALTYPE_I64 && t !== VALTYPE_F32 && t !== VALTYPE_F64) {
      throw new RangeError('wasm: invalid local value type');
    }
    if (cnt > 65536 || allLocalTypes.length + cnt > 65536) throw new RangeError('wasm: too many locals');
    origLocals.push({count: cnt, type: t});
    for (let k = 0; k < cnt; ++k) allLocalTypes.push(t);
  }
  const codeStart = pos;
  if (codeStart >= bodyEnd || buf[bodyEnd - 1] !== 0x0b) throw new RangeError('wasm: invalid function body');
  const codeEnd = bodyEnd - 1;

  // Linear scan: identify suspendable calls, structured control blocks, and exact operand stack
  // contents BEFORE each suspendable call so we can spill/restore them cleanly.
  const instrs = [];
  let siteCount = 0;
  let p = codeStart;
  while (p < codeEnd) {
    const start = p;
    const st = stepInstr(buf, p, codeEnd);
    let siteId = 0;
    if (st.op === 0x10 && taintedSet.has(st.callTarget ?? st.imm0)) {
      siteId = ++siteCount;
    }
    instrs.push({op: st.op, start, end: st.next, imm0: st.imm0, blockType: st.blockType, siteId, spillTypes: null});
    p = st.next;
  }
  if (siteCount === 0) return buf.subarray(bodyStart, bodyEnd);

  // Pass 2a: track block nesting & which sites lie inside each block
  const blockStack = [];
  const blockSites = new Map();
  const elseSites = new Map();
  for (let i = 0; i < instrs.length; ++i) {
    const ins = instrs[i];
    if (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04) {
      const s = new Set();
      blockSites.set(i, s);
      blockStack.push({idx: i, op: ins.op, inElse: false, sites: s, elseSet: null});
    } else if (ins.op === 0x05) {
      const top = blockStack[blockStack.length - 1];
      if (!top || top.op !== 0x04 || top.inElse) throw new RangeError('wasm: invalid else');
      top.inElse = true;
      top.elseSet = new Set();
      elseSites.set(top.idx, top.elseSet);
    } else if (ins.op === 0x0b) {
      if (blockStack.length === 0) throw new RangeError('wasm: unmatched end');
      blockStack.pop();
    } else if (ins.siteId) {
      for (const b of blockStack) {
        if (b.inElse) b.elseSet.add(ins.siteId);
        else b.sites.add(ins.siteId);
      }
    }
  }
  if (blockStack.length !== 0) throw new RangeError('wasm: unclosed block');

  // Pass 2b: lightweight operand type stack + non-aliasing spill pools for both
  // block/loop/if entries with sites and suspendable call sites.
  const valStack = [];
  const stackFrames = []; // [{baseDepth, results, outerUnreachable, prevSpillBase, instrIdx}]
  let unreachable = false;
  let curSpillBase = 0;

  const blockResults = bt => {
    if (bt === 0x40) return [];
    if (bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c) return [bt];
    return types[bt]?.results ?? [];
  };
  const blockSingleResult = bt => {
    if (bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c) return bt;
    if (bt >= 0 && bt < types.length && types[bt].params.length === 0 && types[bt].results.length === 1) {
      return types[bt].results[0];
    }
    return 0;
  };

  const activeSpill = {[VALTYPE_I32]: 0, [VALTYPE_I64]: 0, [VALTYPE_F32]: 0, [VALTYPE_F64]: 0};
  let maxSpillI32 = 0, maxSpillI64 = 0, maxSpillF32 = 0, maxSpillF64 = 0;
  let maxArgI32 = 0, maxArgI64 = 0, maxArgF32 = 0, maxArgF64 = 0;
  const bumpMaxSpill = (si32, si64, sf32, sf64) => {
    if (si32 > maxSpillI32) maxSpillI32 = si32;
    if (si64 > maxSpillI64) maxSpillI64 = si64;
    if (sf32 > maxSpillF32) maxSpillF32 = sf32;
    if (sf64 > maxSpillF64) maxSpillF64 = sf64;
  };

  for (let i = 0; i < instrs.length; ++i) {
    const ins = instrs[i];
    if (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04) {
      if (ins.op === 0x04 && !unreachable) valStack.pop(); // if condition
      const hs = (blockSites.get(i)?.size ?? 0) > 0 || (elseSites.get(i)?.size ?? 0) > 0;
      const prevSpillBase = curSpillBase;
      if (hs && !unreachable && valStack.length > curSpillBase) {
        ins.spillTypes = valStack.slice(curSpillBase);
        for (const t of ins.spillTypes) activeSpill[t]++;
        bumpMaxSpill(activeSpill[VALTYPE_I32], activeSpill[VALTYPE_I64], activeSpill[VALTYPE_F32], activeSpill[VALTYPE_F64]);
      }
      if (hs) curSpillBase = valStack.length;
      stackFrames.push({baseDepth: valStack.length, results: blockResults(ins.blockType), outerUnreachable: unreachable, prevSpillBase, instrIdx: i});
    } else if (ins.op === 0x05) {
      const sf = stackFrames[stackFrames.length - 1];
      valStack.length = sf.baseDepth;
      unreachable = sf.outerUnreachable;
    } else if (ins.op === 0x0b) {
      const sf = stackFrames.pop();
      const bsp = instrs[sf.instrIdx].spillTypes;
      if (bsp) { for (const t of bsp) activeSpill[t]--; }
      curSpillBase = sf.prevSpillBase;
      valStack.length = sf.baseDepth;
      for (const r of sf.results) valStack.push(r);
      unreachable = sf.outerUnreachable;
    } else {
      if (ins.siteId) {
        const ft = allFuncTypes[ins.imm0];
        const spillCount = unreachable ? 0 : Math.max(0, valStack.length - curSpillBase - ft.params.length);
        ins.spillTypes = unreachable ? [] : valStack.slice(curSpillBase, curSpillBase + spillCount);
        let si32 = 0, si64 = 0, sf32 = 0, sf64 = 0;
        for (const t of ins.spillTypes) {
          if (t === VALTYPE_I32) si32++; else if (t === VALTYPE_I64) si64++;
          else if (t === VALTYPE_F32) sf32++; else sf64++;
        }
        bumpMaxSpill(activeSpill[VALTYPE_I32] + si32, activeSpill[VALTYPE_I64] + si64,
                     activeSpill[VALTYPE_F32] + sf32, activeSpill[VALTYPE_F64] + sf64);

        if (spillCount > 0) {
          let ai32 = 0, ai64 = 0, af32 = 0, af64 = 0;
          for (const t of ft.params) {
            if (t === VALTYPE_I32) ai32++; else if (t === VALTYPE_I64) ai64++;
            else if (t === VALTYPE_F32) af32++; else af64++;
          }
          if (ai32 > maxArgI32) maxArgI32 = ai32;
          if (ai64 > maxArgI64) maxArgI64 = ai64;
          if (af32 > maxArgF32) maxArgF32 = af32;
          if (af64 > maxArgF64) maxArgF64 = af64;
        }
      }
      if (!unreachable) {
        const res = applyStackEffect(ins.op, ins.imm0, valStack, allLocalTypes, globalTypes, allFuncTypes, types);
        if (res === 'unreachable') unreachable = true;
      }
    }
  }

  // Allocate spill locals FIRST (so they are included in `savedLocalTypes` and automatically
  // saved/restored across UNWIND/REWIND!), then scratch locals (siteLocal, spLocal, retHolders, args).
  const savedLocalTypes = [...allLocalTypes];
  const spillPools = {[VALTYPE_I32]: [], [VALTYPE_I64]: [], [VALTYPE_F32]: [], [VALTYPE_F64]: []};
  const addSpills = (t, count) => {
    for (let k = 0; k < count; ++k) {
      spillPools[t].push(savedLocalTypes.length);
      savedLocalTypes.push(t);
    }
  };
  addSpills(VALTYPE_I32, maxSpillI32);
  addSpills(VALTYPE_I64, maxSpillI64);
  addSpills(VALTYPE_F32, maxSpillF32);
  addSpills(VALTYPE_F64, maxSpillF64);

  let nextExtra = savedLocalTypes.length;
  const siteLocal = nextExtra++;
  const spLocal = nextExtra++;
  const retI32 = nextExtra++;
  const retI64 = nextExtra++;
  const retF32 = nextExtra++;
  const retF64 = nextExtra++;
  const argPools = {[VALTYPE_I32]: [], [VALTYPE_I64]: [], [VALTYPE_F32]: [], [VALTYPE_F64]: []};
  for (let k = 0; k < maxArgI32; ++k) argPools[VALTYPE_I32].push(nextExtra++);
  for (let k = 0; k < maxArgI64; ++k) argPools[VALTYPE_I64].push(nextExtra++);
  for (let k = 0; k < maxArgF32; ++k) argPools[VALTYPE_F32].push(nextExtra++);
  for (let k = 0; k < maxArgF64; ++k) argPools[VALTYPE_F64].push(nextExtra++);
  const retHolder = t => t === VALTYPE_I32 ? retI32 : t === VALTYPE_I64 ? retI64 : t === VALTYPE_F32 ? retF32 : retF64;

  const out = [];
  const extraDecls = [];
  if (maxSpillI32) extraDecls.push({count: maxSpillI32, type: VALTYPE_I32});
  if (maxSpillI64) extraDecls.push({count: maxSpillI64, type: VALTYPE_I64});
  if (maxSpillF32) extraDecls.push({count: maxSpillF32, type: VALTYPE_F32});
  if (maxSpillF64) extraDecls.push({count: maxSpillF64, type: VALTYPE_F64});
  extraDecls.push({count: 3, type: VALTYPE_I32}); // siteLocal, spLocal, retI32
  extraDecls.push({count: 1, type: VALTYPE_I64}); // retI64
  extraDecls.push({count: 1, type: VALTYPE_F32}); // retF32
  extraDecls.push({count: 1, type: VALTYPE_F64}); // retF64
  if (maxArgI32) extraDecls.push({count: maxArgI32, type: VALTYPE_I32});
  if (maxArgI64) extraDecls.push({count: maxArgI64, type: VALTYPE_I64});
  if (maxArgF32) extraDecls.push({count: maxArgF32, type: VALTYPE_F32});
  if (maxArgF64) extraDecls.push({count: maxArgF64, type: VALTYPE_F64});

  writeUleb(out, origLocals.length + extraDecls.length);
  for (const d of origLocals) { writeUleb(out, d.count); out.push(d.type); }
  for (const d of extraDecls) { writeUleb(out, d.count); out.push(d.type); }

  function emitAsyncBase() { emitGlobalGet(out, asyncGlobalIdx); }

  function emitUnwindReturn(siteId) {
    emitAsyncBase();
    emitLoad(out, VALTYPE_I32, 0);
    emitI32Const(out, 1);
    out.push(0x46); // i32.eq
    out.push(0x04, 0x40); // if (void)
    emitAsyncBase();
    emitLoad(out, VALTYPE_I32, 4);
    emitLocalSet(out, spLocal);
    let off = 0;
    for (let li = 0; li < savedLocalTypes.length; ++li) {
      const t = savedLocalTypes[li];
      emitLocalGet(out, spLocal);
      emitLocalGet(out, li);
      emitStore(out, t, off);
      off += valSize(t);
    }
    emitLocalGet(out, spLocal);
    emitI32Const(out, siteId);
    emitStore(out, VALTYPE_I32, off);
    off += 4;
    emitAsyncBase();
    emitLocalGet(out, spLocal);
    emitI32Const(out, off);
    out.push(0x6a); // i32.add
    emitStore(out, VALTYPE_I32, 4);
    for (const rt of funcType.results) emitConstZero(out, rt);
    out.push(0x0f); // return
    out.push(0x0b); // end if
  }

  // Prologue: pop saved frame (orig locals + spill locals + siteId) when REWINDING (state == 2)
  {
    let totalFrameBytes = 4;
    for (const t of savedLocalTypes) totalFrameBytes += valSize(t);
    emitAsyncBase();
    emitLoad(out, VALTYPE_I32, 0);
    emitI32Const(out, 2);
    out.push(0x46);
    out.push(0x04, 0x40);
    emitAsyncBase();
    emitLoad(out, VALTYPE_I32, 4);
    emitI32Const(out, totalFrameBytes);
    out.push(0x6b);
    emitLocalSet(out, spLocal);
    emitAsyncBase();
    emitLocalGet(out, spLocal);
    emitStore(out, VALTYPE_I32, 4);
    let off = 0;
    for (let li = 0; li < savedLocalTypes.length; ++li) {
      const t = savedLocalTypes[li];
      emitLocalGet(out, spLocal);
      emitLoad(out, t, off);
      emitLocalSet(out, li);
      off += valSize(t);
    }
    emitLocalGet(out, spLocal);
    emitLoad(out, VALTYPE_I32, off);
    emitLocalSet(out, siteLocal);
    out.push(0x0b);
  }

  function emitSiteInSet(siteSet) {
    if (!siteSet || siteSet.size === 0) { emitI32Const(out, 0); return; }
    let first = true;
    for (const sid of siteSet) {
      emitLocalGet(out, siteLocal);
      emitI32Const(out, sid);
      out.push(0x46);
      if (!first) out.push(0x72);
      first = false;
    }
  }

  const ctrlStack = [];
  let topGuardOpen = false;
  const emitSpillUsed = {[VALTYPE_I32]: 0, [VALTYPE_I64]: 0, [VALTYPE_F32]: 0, [VALTYPE_F64]: 0};

  function spillBlockEntry(spills, wasOpen) {
    if (!spills || spills.length === 0) return [];
    const assign = [];
    for (const t of spills) assign.push(spillPools[t][emitSpillUsed[t]++]);
    if (wasOpen) {
      for (let k = assign.length - 1; k >= 0; --k) emitLocalSet(out, assign[k]);
    } else {
      for (let k = assign.length - 1; k >= 0; --k) {
        const t = spills[k];
        const tmp = t === VALTYPE_I32 ? spLocal : retHolder(t);
        emitLocalSet(out, tmp);
        emitLocalGet(out, siteLocal);
        out.push(0x45, 0x04, 0x40);
        emitLocalGet(out, tmp);
        emitLocalSet(out, assign[k]);
        out.push(0x0b);
      }
    }
    return assign;
  }

  function openGuard() {
    const top = ctrlStack.length ? ctrlStack[ctrlStack.length - 1] : null;
    if (top) {
      if (!top.guardOpen) {
        emitLocalGet(out, siteLocal);
        out.push(0x45);
        out.push(0x04, 0x40);
        top.guardOpen = true;
      }
    } else if (!topGuardOpen) {
      emitLocalGet(out, siteLocal);
      out.push(0x45);
      out.push(0x04, 0x40);
      topGuardOpen = true;
    }
  }

  function closeGuard() {
    const top = ctrlStack.length ? ctrlStack[ctrlStack.length - 1] : null;
    if (top) {
      if (top.guardOpen) { out.push(0x0b); top.guardOpen = false; }
    } else if (topGuardOpen) {
      out.push(0x0b);
      topGuardOpen = false;
    }
  }

  function adjustBranchDepth(depth) {
    if (depth > ctrlStack.length) throw new RangeError('wasm: invalid branch depth');
    let extra = 0;
    for (let d = 0; d <= depth; ++d) {
      const idx = ctrlStack.length - 1 - d;
      if (idx >= 0) {
        if (ctrlStack[idx].guardOpen) extra++;
      } else if (topGuardOpen) {
        extra++;
      }
    }
    return depth + extra;
  }

  for (let i = 0; i < instrs.length; ++i) {
    const ins = instrs[i];
    const hasSitesHere = (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04) &&
      ((blockSites.get(i)?.size ?? 0) > 0 || (elseSites.get(i)?.size ?? 0) > 0);

    if (ins.op === 0x04 && hasSitesHere) {
      const wasOpen = ctrlStack.length ? ctrlStack[ctrlStack.length - 1].guardOpen : topGuardOpen;
      emitLocalSet(out, retI32);
      const bsp = spillBlockEntry(ins.spillTypes, wasOpen);
      closeGuard();
      emitLocalGet(out, siteLocal);
      out.push(0x45);
      out.push(0x04, VALTYPE_I32);
      emitLocalGet(out, retI32);
      out.push(0x05);
      emitSiteInSet(blockSites.get(i));
      out.push(0x0b);
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      const rt = blockSingleResult(ins.blockType);
      ctrlStack.push({op: 0x04, resultType: rt, hasSites: true, guardOpen: false, spillAssign: bsp});
      continue;
    }

    if ((ins.op === 0x02 || ins.op === 0x03) && hasSitesHere) {
      const wasOpen = ctrlStack.length ? ctrlStack[ctrlStack.length - 1].guardOpen : topGuardOpen;
      const bsp = spillBlockEntry(ins.spillTypes, wasOpen);
      closeGuard();
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      const rt = blockSingleResult(ins.blockType);
      ctrlStack.push({op: ins.op, resultType: rt, hasSites: true, guardOpen: false, spillAssign: bsp});
      continue;
    }

    if (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04) {
      const inPureBlock = ctrlStack.some(b => !b.hasSites);
      if (!inPureBlock) openGuard();
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      ctrlStack.push({op: ins.op, resultType: 0, hasSites: false, guardOpen: false, spillAssign: []});
      continue;
    }

    if (ins.op === 0x05) {
      const top = ctrlStack[ctrlStack.length - 1];
      if (top.hasSites) {
        if (top.resultType && top.guardOpen) {
          emitLocalSet(out, retHolder(top.resultType));
          closeGuard();
          emitLocalGet(out, retHolder(top.resultType));
        } else {
          closeGuard();
          if (top.resultType) emitConstZero(out, top.resultType);
        }
      }
      out.push(0x05);
      continue;
    }

    if (ins.op === 0x0b) {
      const top = ctrlStack[ctrlStack.length - 1];
      if (top.hasSites) {
        if (top.resultType && top.guardOpen) {
          emitLocalSet(out, retHolder(top.resultType));
          closeGuard();
          emitLocalGet(out, retHolder(top.resultType));
        } else {
          closeGuard();
          if (top.resultType) emitConstZero(out, top.resultType);
        }
      }
      out.push(0x0b);
      ctrlStack.pop();
      if ((top.spillAssign && top.spillAssign.length > 0) || top.resultType) {
        if (top.resultType) emitLocalSet(out, retHolder(top.resultType));
        openGuard();
        if (top.spillAssign) {
          for (let k = 0; k < top.spillAssign.length; ++k) {
            emitLocalGet(out, top.spillAssign[k]);
            emitSpillUsed[savedLocalTypes[top.spillAssign[k]]]--;
          }
        }
        if (top.resultType) emitLocalGet(out, retHolder(top.resultType));
      }
      continue;
    }

    if (ins.siteId) {
      openGuard(); // ensure 0-arg calls (like fork() / getpid()) are STILL guarded on rewind!
      const calleeType = allFuncTypes[ins.imm0];
      const hasRet = calleeType.results.length === 1;
      const retType = hasRet ? calleeType.results[0] : 0;
      const spills = ins.spillTypes || [];

      // Assign specific local indices for each spilled value (in bottom-to-top stack order)
      const spillAssign = [];
      if (spills.length > 0) {
        const used = {
          [VALTYPE_I32]: emitSpillUsed[VALTYPE_I32], [VALTYPE_I64]: emitSpillUsed[VALTYPE_I64],
          [VALTYPE_F32]: emitSpillUsed[VALTYPE_F32], [VALTYPE_F64]: emitSpillUsed[VALTYPE_F64],
        };
        for (const t of spills) spillAssign.push(spillPools[t][used[t]++]);
        // Pop call args first (top-to-bottom), then pop spilled values (top-to-bottom),
        // then push call args back (bottom-to-top) and execute the call with an empty outer stack!
        const argAssign = [];
        const argUsed = {[VALTYPE_I32]: 0, [VALTYPE_I64]: 0, [VALTYPE_F32]: 0, [VALTYPE_F64]: 0};
        for (const t of calleeType.params) argAssign.push(argPools[t][argUsed[t]++]);
        for (let k = argAssign.length - 1; k >= 0; --k) emitLocalSet(out, argAssign[k]);
        for (let k = spillAssign.length - 1; k >= 0; --k) emitLocalSet(out, spillAssign[k]);
        for (let k = 0; k < argAssign.length; ++k) emitLocalGet(out, argAssign[k]);
      }

      // Normal call inside open guard:
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      if (hasRet) emitLocalSet(out, retHolder(retType));
      closeGuard();

      // Rewind path for this siteId:
      emitLocalGet(out, siteLocal);
      emitI32Const(out, ins.siteId);
      out.push(0x46);
      out.push(0x04, 0x40);
      if (ins.imm0 === syscallFuncIdx) {
        emitAsyncBase();
        emitI32Const(out, 0);
        emitStore(out, VALTYPE_I32, 0);
        emitI32Const(out, 0);
        emitLocalSet(out, siteLocal);
        if (hasRet) {
          emitAsyncBase();
          emitLoad(out, retType, 8);
          emitLocalSet(out, retHolder(retType));
        }
      } else {
        emitI32Const(out, 0);
        emitLocalSet(out, siteLocal);
        for (const pt of calleeType.params) emitConstZero(out, pt);
        for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
        if (hasRet) emitLocalSet(out, retHolder(retType));
      }
      out.push(0x0b);

      // Unwind check (saves orig locals + spill locals + siteId!)
      emitUnwindReturn(ins.siteId);

      // Re-open guard, restore spilled stack values in original order, then push call result!
      openGuard();
      for (let k = 0; k < spillAssign.length; ++k) emitLocalGet(out, spillAssign[k]);
      if (hasRet) emitLocalGet(out, retHolder(retType));
      continue;
    }

    const inPureBlock = ctrlStack.some(b => !b.hasSites);
    if (!inPureBlock) openGuard();
    if (ins.op === 0x0c || ins.op === 0x0d) {
      let [depth] = readUleb(buf, ins.start + 1);
      out.push(ins.op);
      writeUleb(out, adjustBranchDepth(depth));
      continue;
    }
    if (ins.op === 0x0e) { // br_table: adjust every target depth!
      let q = ins.start + 1;
      let count; [count, q] = readUleb(buf, q);
      out.push(0x0e);
      writeUleb(out, count);
      for (let t = 0; t <= count; ++t) {
        let d; [d, q] = readUleb(buf, q);
        writeUleb(out, adjustBranchDepth(d));
      }
      continue;
    }
    for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
  }

  if (topGuardOpen) {
    if (funcType.results.length > 0) out.push(0x0f); // return fallthrough value inside guard
    closeGuard();
    for (const rt of funcType.results) emitConstZero(out, rt);
  }
  out.push(0x0b);
  return new Uint8Array(out);
}

// Append one imported mutable i32 global ("vmia", "__async_base") to the Import Section so
// async stack base can be allocated dynamically via memory.grow(1) with zero address collision!
function addGlobalImport(buf, sections, importSec) {
  const nameMod = [4, 0x76, 0x6d, 0x69, 0x61]; // "vmia"
  const nameField = [12, 0x5f, 0x5f, 0x61, 0x73, 0x79, 0x6e, 0x63, 0x5f, 0x62, 0x61, 0x73, 0x65]; // "__async_base"
  const entry = new Uint8Array([...nameMod, ...nameField, 0x03, VALTYPE_I32, 0x01]); // kind=global, i32, mutable=1

  let p = importSec.dataStart;
  let oldCount; [oldCount, p] = readUleb(buf, p);
  const body = buf.subarray(p, importSec.dataEnd);
  const newCountBytes = [];
  writeUleb(newCountBytes, oldCount + 1);
  const newDataLen = newCountBytes.length + body.length + entry.length;
  const secHdr = [2];
  writeUleb(secHdr, newDataLen);
  const sec = new Uint8Array(secHdr.length + newDataLen);
  let at = 0;
  sec.set(secHdr, at); at += secHdr.length;
  sec.set(newCountBytes, at); at += newCountBytes.length;
  sec.set(body, at); at += body.length;
  sec.set(entry, at);
  return sec;
}

// Shift all existing global indices >= insertedGlobalIdx by +1 in Global/Export/Code sections.
function shiftGlobalRefsInCode(buf, bodyStart, bodyEnd, minIdx) {
  let pos = bodyStart;
  let lc; [lc, pos] = readUleb(buf, pos, bodyEnd);
  for (let i = 0; i < lc; ++i) { [, pos] = readUleb(buf, pos, bodyEnd); if (pos >= bodyEnd) throw new RangeError('wasm: truncated locals'); pos++; }
  if (pos >= bodyEnd || buf[bodyEnd - 1] !== 0x0b) throw new RangeError('wasm: invalid body');
  const out = [];
  for (let k = bodyStart; k < pos; ++k) out.push(buf[k]);
  let p = pos;
  const end = bodyEnd - 1;
  while (p < end) {
    const start = p;
    const st = stepInstr(buf, p, end);
    if ((st.op === 0x23 || st.op === 0x24) && st.imm0 >= minIdx) {
      if (st.imm0 === 0xffffffff) throw new RangeError('wasm: global index overflow');
      out.push(st.op);
      writeUleb(out, st.imm0 + 1);
    } else {
      for (let k = start; k < st.next; ++k) out.push(buf[k]);
    }
    p = st.next;
  }
  out.push(0x0b);
  return new Uint8Array(out);
}

function shiftGlobalRefsInExport(buf, exportSec, minIdx) {
  let p = exportSec.dataStart;
  let n; [n, p] = readUleb(buf, p, exportSec.dataEnd);
  if (n > 65536) throw new RangeError('wasm: too many exports');
  const out = [];
  writeUleb(out, n);
  for (let i = 0; i < n; ++i) {
    let len; [len, p] = readUleb(buf, p, exportSec.dataEnd);
    if (len > exportSec.dataEnd - p) throw new RangeError('wasm: truncated export');
    writeUleb(out, len);
    for (let k = 0; k < len; ++k) out.push(buf[p++]);
    if (p >= exportSec.dataEnd) throw new RangeError('wasm: truncated export kind');
    const kind = buf[p++];
    let idx; [idx, p] = readUleb(buf, p, exportSec.dataEnd);
    if (kind === 3 && idx === 0xffffffff) throw new RangeError('wasm: export global index overflow');
    out.push(kind);
    writeUleb(out, (kind === 3 && idx >= minIdx) ? idx + 1 : idx);
  }
  const hdr = [7];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

export function instrumentNativeWasm(bytes) {
  const buf = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  const sections = parseSections(buf);

  const types = [];
  let syscallFuncIdx = -1;
  let numImportedFuncs = 0;
  let numImportedGlobals = 0;
  const importedGlobalTypes = [];
  const definedGlobalTypes = [];
  const definedFuncTypeIdxs = [];
  let meta = null;

  for (const sec of sections) {
    let p = sec.dataStart;
    if (sec.id === 1) {
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        p++;
        let pc; [pc, p] = readUleb(buf, p);
        const params = [];
        for (let k = 0; k < pc; ++k) params.push(buf[p++]);
        let rc; [rc, p] = readUleb(buf, p);
        const results = [];
        for (let k = 0; k < rc; ++k) results.push(buf[p++]);
        types.push({params, results});
      }
    } else if (sec.id === 2) {
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        let mlen; [mlen, p] = readUleb(buf, p);
        const mod = new TextDecoder().decode(buf.subarray(p, p + mlen));
        p += mlen;
        let nlen; [nlen, p] = readUleb(buf, p);
        const name = new TextDecoder().decode(buf.subarray(p, p + nlen));
        p += nlen;
        const kind = buf[p++];
        if (kind === 0) {
          let tidx; [tidx, p] = readUleb(buf, p);
          if (mod === 'vmia' && name === 'syscall') syscallFuncIdx = numImportedFuncs;
          definedFuncTypeIdxs.push(tidx);
          numImportedFuncs++;
        } else if (kind === 1) {
          p++; const flags = buf[p++]; [, p] = readUleb(buf, p); if (flags & 1) [, p] = readUleb(buf, p);
        } else if (kind === 2) {
          const flags = buf[p++]; [, p] = readUleb(buf, p); if (flags & 1) [, p] = readUleb(buf, p);
        } else if (kind === 3) {
          importedGlobalTypes.push(buf[p++]);
          p++; // mutability
          numImportedGlobals++;
        }
      }
    } else if (sec.id === 3) {
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        let tidx; [tidx, p] = readUleb(buf, p);
        definedFuncTypeIdxs.push(tidx);
      }
    } else if (sec.id === 6) { // Global section
      let n; [n, p] = readUleb(buf, p, sec.dataEnd);
      if (n > 65536) throw new RangeError('wasm: too many globals');
      for (let i = 0; i < n; ++i) {
        if (p + 2 > sec.dataEnd) throw new RangeError('wasm: truncated global');
        definedGlobalTypes.push(buf[p++]);
        p++; // mutability
        while (p < sec.dataEnd && buf[p] !== 0x0b) p = stepInstr(buf, p, sec.dataEnd).next;
        if (p >= sec.dataEnd || buf[p] !== 0x0b) throw new RangeError('wasm: unterminated global init');
        p++; // 0x0b
      }
    } else if (sec.id === 0) {
      let nlen; [nlen, p] = readUleb(buf, p);
      const name = new TextDecoder().decode(buf.subarray(p, p + nlen));
      p += nlen;
      if (name === 'vmia.meta' && sec.dataEnd - p >= 12) {
        const dv = new DataView(buf.buffer, buf.byteOffset + p, sec.dataEnd - p);
        if (buf[p] === 0x56 && buf[p + 1] === 0x4d && buf[p + 2] === 0x49 && buf[p + 3] === 0x41) {
          const flags = dv.getUint32(4, true);
          const asyncBase = dv.getUint32(8, true);
          const bitset = buf.subarray(p + 12, sec.dataEnd);
          meta = {flags, asyncBase, bitset};
        }
      }
    }
  }

  if (syscallFuncIdx < 0 || (meta && (meta.flags & 1) === 0)) {
    return {
      bytes: buf,
      dynamicAsyncBase: false,
      asyncBase: meta?.asyncBase ?? 0,
      instrumented: false,
      stats: {hasMeta: !!meta, fastBypass: true, totalFuncs: definedFuncTypeIdxs.length - numImportedFuncs, rewrittenFuncs: 0, passthroughBytes: buf.length, totalCodeBytes: 0},
    };
  }

  const allFuncTypes = definedFuncTypeIdxs.map(tidx => types[tidx]);
  const numDefined = definedFuncTypeIdxs.length - numImportedFuncs;
  const codeSec = sections.find(s => s.id === 10);
  const importSec = sections.find(s => s.id === 2);
  if (!codeSec || !importSec) {
    return {bytes: buf, dynamicAsyncBase: false, asyncBase: 0, instrumented: false, stats: {hasMeta: !!meta, fastBypass: true, totalFuncs: 0, rewrittenFuncs: 0, passthroughBytes: 0, totalCodeBytes: 0}};
  }

  const funcBodies = [];
  {
    let p = codeSec.dataStart;
    let n; [n, p] = readUleb(buf, p);
    for (let i = 0; i < n; ++i) {
      const entryStart = p;
      let sz; [sz, p] = readUleb(buf, p);
      funcBodies.push({entryStart, bodyStart: p, bodyEnd: p + sz, size: sz});
      p += sz;
    }
  }

  // Taint analysis: bitset from vmia.meta or fast call-opcode scan
  const tainted = new Set([syscallFuncIdx]);
  if (meta && (meta.flags & 2) && meta.bitset.length > 0) {
    for (let i = 0; i < numDefined; ++i) {
      if ((meta.bitset[i >> 3] >> (i & 7)) & 1) tainted.add(numImportedFuncs + i);
    }
  } else {
    const directCalls = Array.from({length: numDefined}, () => []);
    for (let i = 0; i < numDefined; ++i) {
      let p = funcBodies[i].bodyStart;
      let lc; [lc, p] = readUleb(buf, p);
      for (let k = 0; k < lc; ++k) { [, p] = readUleb(buf, p); p++; }
      const end = funcBodies[i].bodyEnd - 1;
      while (p < end) {
        const st = stepInstr(buf, p);
        if (st.op === 0x10) directCalls[i].push(st.imm0);
        p = st.next;
      }
    }
    let changed = true;
    while (changed) {
      changed = false;
      for (let i = 0; i < numDefined; ++i) {
        const fidx = numImportedFuncs + i;
        if (tainted.has(fidx)) continue;
        for (const cal of directCalls[i]) {
          if (tainted.has(cal)) { tainted.add(fidx); changed = true; break; }
        }
      }
    }
  }

  // We append one imported global `vmia.__async_base` at index `asyncGlobalIdx = numImportedGlobals`.
  // Existing defined globals (indices >= numImportedGlobals) shift by +1.
  // Note: for untainted functions that don't reference any global (or when definedGlobalTypes.length === 0),
  // we still do pure raw memcpy passthrough!
  const asyncGlobalIdx = numImportedGlobals;
  const needGlobalShift = definedGlobalTypes.length > 0;
  const shiftedGlobalTypes = [...importedGlobalTypes, VALTYPE_I32, ...definedGlobalTypes];

  const newCodeChunks = [];
  const countHdr = [];
  writeUleb(countHdr, numDefined);
  newCodeChunks.push(new Uint8Array(countHdr));

  let rewrittenFuncs = 0;
  let passthroughBytes = 0;
  let totalCodeBytes = 0;

  for (let i = 0; i < numDefined; ++i) {
    const fb = funcBodies[i];
    totalCodeBytes += fb.size;
    const fidx = numImportedFuncs + i;
    if (!tainted.has(fidx)) {
      if (!needGlobalShift) {
        newCodeChunks.push(buf.subarray(fb.entryStart, fb.bodyEnd));
      } else {
        // Quick byte check: if no 0x23/0x24 (global.get/set) byte appears in the body, pure memcpy!
        const raw = buf.subarray(fb.bodyStart, fb.bodyEnd);
        let hasGlobalOp = false;
        for (let k = 0; k < raw.length; ++k) {
          if (raw[k] === 0x23 || raw[k] === 0x24) { hasGlobalOp = true; break; }
        }
        if (!hasGlobalOp) {
          newCodeChunks.push(buf.subarray(fb.entryStart, fb.bodyEnd));
        } else {
          const shifted = shiftGlobalRefsInCode(buf, fb.bodyStart, fb.bodyEnd, asyncGlobalIdx);
          const szHdr = [];
          writeUleb(szHdr, shifted.length);
          newCodeChunks.push(new Uint8Array(szHdr), shifted);
        }
      }
      passthroughBytes += fb.size;
    } else {
      // If globals shifted, shift original global refs in this tainted body first, then rewrite
      let srcBuf = buf, bStart = fb.bodyStart, bEnd = fb.bodyEnd;
      if (needGlobalShift) {
        srcBuf = shiftGlobalRefsInCode(buf, fb.bodyStart, fb.bodyEnd, asyncGlobalIdx);
        bStart = 0;
        bEnd = srcBuf.length;
      }
      const rewritten = rewriteFunctionBody(
        srcBuf, bStart, bEnd, allFuncTypes[fidx], allFuncTypes, types, shiftedGlobalTypes,
        tainted, syscallFuncIdx, asyncGlobalIdx,
      );
      const szHdr = [];
      writeUleb(szHdr, rewritten.length);
      newCodeChunks.push(new Uint8Array(szHdr), rewritten);
      rewrittenFuncs++;
    }
  }

  let newCodeDataLen = 0;
  for (const c of newCodeChunks) newCodeDataLen += c.length;
  const newCodeSecHdr = [10];
  writeUleb(newCodeSecHdr, newCodeDataLen);
  const newCodeSec = new Uint8Array(newCodeSecHdr.length + newCodeDataLen);
  newCodeSec.set(newCodeSecHdr, 0);
  let cat = newCodeSecHdr.length;
  for (const c of newCodeChunks) { newCodeSec.set(c, cat); cat += c.length; }

  const newImportSec = addGlobalImport(buf, sections, importSec);

  // Reassemble all sections in order
  const parts = [buf.subarray(0, 8)];
  for (const sec of sections) {
    if (sec.id === 2) parts.push(newImportSec);
    else if (sec.id === 7 && needGlobalShift) parts.push(shiftGlobalRefsInExport(buf, sec, asyncGlobalIdx));
    else if (sec.id === 10) parts.push(newCodeSec);
    else parts.push(buf.subarray(sec.start, sec.end));
  }
  let totalLen = 0;
  for (const part of parts) totalLen += part.length;
  const out = new Uint8Array(totalLen);
  let at = 0;
  for (const part of parts) { out.set(part, at); at += part.length; }

  return {
    bytes: out,
    dynamicAsyncBase: true,
    asyncBase: 0,
    instrumented: rewrittenFuncs > 0,
    stats: {hasMeta: !!meta, fastBypass: false, totalFuncs: numDefined, rewrittenFuncs, passthroughBytes, totalCodeBytes},
  };
}
