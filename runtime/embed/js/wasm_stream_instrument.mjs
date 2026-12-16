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
const VALTYPE_V128 = 0x7b;
const LOOP_FUEL_BUDGET = 1000000;
const NR_VMIA_FUEL_YIELD = 0x564d0005;

export const VMIA_META_NEEDS_ASYNC = 0x01;
export const VMIA_META_HAS_BITSET = 0x02;
export const VMIA_META_PRE_INSTRUMENTED = 0x04;
export const VMIA_META_SINGLE_THREADED = 0x08;
export const VMIA_META_HAS_LOOP_FUEL = 0x10;
export const VMIA_META_HAS_FPCAST_EMU = 0x20;

export function readVmiaMeta(bytes) {
  const buf = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  if (buf.length < 8 || buf[0] !== 0x00 || buf[1] !== 0x61 || buf[2] !== 0x73 || buf[3] !== 0x6d) return null;
  let pos = 8;
  while (pos < buf.length) {
    const id = buf[pos++];
    let size; [size, pos] = readUleb(buf, pos);
    const dataEnd = pos + size;
    if (id === 0 && size >= 22) {
      let p = pos;
      let nlen; [nlen, p] = readUleb(buf, p);
      if (nlen === 9 && p + 9 + 12 <= dataEnd &&
          buf[p] === 0x76 && buf[p + 1] === 0x6d && buf[p + 2] === 0x69 && buf[p + 3] === 0x61 &&
          buf[p + 4] === 0x2e && buf[p + 5] === 0x6d && buf[p + 6] === 0x65 && buf[p + 7] === 0x74 && buf[p + 8] === 0x61) {
        p += 9;
        if (buf[p] === 0x56 && buf[p + 1] === 0x4d && buf[p + 2] === 0x49 && buf[p + 3] === 0x41) {
          const dv = new DataView(buf.buffer, buf.byteOffset + p, dataEnd - p);
          return {
            flags: dv.getUint32(4, true),
            asyncBase: dv.getUint32(8, true),
            bitset: buf.subarray(p + 12, dataEnd),
          };
        }
      }
    }
    pos = dataEnd;
  }
  return null;
}

function makeVmiaMetaSection(flags, asyncBase = 0) {
  const name = [0x76, 0x6d, 0x69, 0x61, 0x2e, 0x6d, 0x65, 0x74, 0x61]; // "vmia.meta"
  const payload = new Uint8Array(1 + name.length + 12);
  payload[0] = name.length;
  payload.set(name, 1);
  const off = 1 + name.length;
  payload[off] = 0x56; payload[off + 1] = 0x4d; payload[off + 2] = 0x49; payload[off + 3] = 0x41; // "VMIA"
  const dv = new DataView(payload.buffer, off, 12);
  dv.setUint32(4, flags >>> 0, true);
  dv.setUint32(8, asyncBase >>> 0, true);
  const hdr = [0];
  writeUleb(hdr, payload.length);
  const out = new Uint8Array(hdr.length + payload.length);
  out.set(hdr, 0);
  out.set(payload, hdr.length);
  return out;
}

function readUleb(buf, pos) {
  let val = 0, shift = 0;
  while (true) {
    const b = buf[pos++];
    val |= (b & 0x7f) << shift;
    if ((b & 0x80) === 0) return [val >>> 0, pos];
    shift += 7;
  }
}

function readSleb(buf, pos) {
  let val = 0, shift = 0, b;
  do {
    b = buf[pos++];
    val |= (b & 0x7f) << shift;
    shift += 7;
  } while (b & 0x80);
  if (shift < 32 && (b & 0x40)) val |= (~0 << shift);
  return [val, pos];
}

function readSleb64Skip(buf, pos) {
  while (buf[pos++] & 0x80) {}
  return pos;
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
  return t === VALTYPE_V128 ? 16 : (t === VALTYPE_I64 || t === VALTYPE_F64) ? 8 : 4;
}

function emitConstZero(out, t) {
  if (t === VALTYPE_I32) { out.push(0x41, 0x00); }
  else if (t === VALTYPE_I64) { out.push(0x42, 0x00); }
  else if (t === VALTYPE_F32) { out.push(0x43, 0, 0, 0, 0); }
  else if (t === VALTYPE_F64) { out.push(0x44, 0, 0, 0, 0, 0, 0, 0, 0); }
  else if (t === VALTYPE_V128) { out.push(0xfd, 0x0c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0); }
}

function emitLoad(out, t, offset) {
  if (t === VALTYPE_V128) {
    out.push(0xfd, 0x00);
    writeUleb(out, 2);
    writeUleb(out, offset);
    return;
  }
  const op = t === VALTYPE_I32 ? 0x28 : t === VALTYPE_I64 ? 0x29 : t === VALTYPE_F32 ? 0x2a : 0x2b;
  const align = (t === VALTYPE_I64 || t === VALTYPE_F64) ? 3 : 2;
  out.push(op);
  writeUleb(out, align);
  writeUleb(out, offset);
}

function emitStore(out, t, offset) {
  if (t === VALTYPE_V128) {
    out.push(0xfd, 0x0b);
    writeUleb(out, 2);
    writeUleb(out, offset);
    return;
  }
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
function stepInstr(buf, pos) {
  const op = buf[pos++];
  let imm0 = -1, imm1 = -1, blockType = 0x40;
  switch (op) {
    case 0x00: case 0x01: case 0x05: case 0x0b: case 0x0f:
    case 0x1a: case 0x1b:
      break;
    case 0x02: case 0x03: case 0x04: case 0x06: { // block, loop, if, try: blocktype
      const bt = buf[pos];
      if (bt === 0x40 || bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c || bt === 0x7b) {
        blockType = bt;
        pos++;
      } else {
        [blockType, pos] = readSleb(buf, pos);
      }
      break;
    }
    case 0x07: case 0x08: case 0x09: case 0x18: { // catch, throw, rethrow, delegate
      [imm0, pos] = readUleb(buf, pos);
      break;
    }
    case 0x0a: case 0x19: // throw_ref, catch_all
      break;
    case 0x1f: { // try_table: blocktype + vec(catch)
      const bt = buf[pos];
      if (bt === 0x40 || bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c || bt === 0x7b) {
        blockType = bt;
        pos++;
      } else {
        [blockType, pos] = readSleb(buf, pos);
      }
      let n; [n, pos] = readUleb(buf, pos);
      for (let i = 0; i < n; ++i) {
        const kind = buf[pos++];
        if (kind === 0 || kind === 1) { [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos); }
        else { [, pos] = readUleb(buf, pos); }
      }
      break;
    }
    case 0x0c: case 0x0d: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x0e: { // br_table
      let n;
      [n, pos] = readUleb(buf, pos);
      for (let i = 0; i <= n; ++i) [, pos] = readUleb(buf, pos);
      break;
    }
    case 0x10: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x11: { [imm0, pos] = readUleb(buf, pos); [imm1, pos] = readUleb(buf, pos); break; }
    case 0x1c: { let n; [n, pos] = readUleb(buf, pos); imm0 = n ? buf[pos] : VALTYPE_I32; pos += n; break; }
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
    case 0x25: case 0x26: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x3f: case 0x40: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x41: { [, pos] = readSleb(buf, pos); break; }
    case 0x42: { pos = readSleb64Skip(buf, pos); break; }
    case 0x43: { pos += 4; break; }
    case 0x44: { pos += 8; break; }
    case 0xfc: {
      [imm0, pos] = readUleb(buf, pos);
      if (imm0 === 8 || imm0 === 10 || imm0 === 12 || imm0 === 14) {
        [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos);
      } else if (imm0 >= 9 && imm0 <= 17) {
        [, pos] = readUleb(buf, pos);
      }
      break;
    }
    case 0xd0: { [, pos] = readSleb(buf, pos); break; } // ref.null heaptype
    case 0xd1: break; // ref.is_null
    case 0xd2: { [, pos] = readUleb(buf, pos); break; } // ref.func funcidx
    case 0xfe: { // atomics prefix
      [imm0, pos] = readUleb(buf, pos);
      if (imm0 === 0x03) pos++; // atomic.fence 0x00
      else { [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos); }
      break;
    }
    case 0xfd: {
      [imm0, pos] = readUleb(buf, pos);
      if (imm0 <= 11 || (imm0 >= 84 && imm0 <= 93)) {
        [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos);
        if (imm0 >= 84 && imm0 <= 91) pos++;
      } else if (imm0 === 12 || imm0 === 13) pos += 16;
      else if (imm0 >= 21 && imm0 <= 34) pos++;
      break;
    }
    default: {
      if (op >= 0x28 && op <= 0x3e) {
        [, pos] = readUleb(buf, pos);
        [, pos] = readUleb(buf, pos);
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
    case 0x00: case 0x08: case 0x09: case 0x0a: case 0x0c: case 0x0e: case 0x0f: // unreachable, throw, rethrow, throw_ref, br, br_table, return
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
    case 0x25: pop(1); push(0x70); break; // table.get
    case 0x26: pop(2); break; // table.set
    case 0xd0: case 0xd2: push(0x70); break; // ref.null / ref.func
    case 0xd1: pop(1); push(VALTYPE_I32); break; // ref.is_null
    case 0xfd: { // SIMD128
      if (imm0 <= 10 || (imm0 >= 15 && imm0 <= 20) || (imm0 >= 92 && imm0 <= 98) ||
          imm0 === 77 || (imm0 >= 103 && imm0 <= 106) || imm0 === 116 || imm0 === 117 ||
          imm0 === 122 || (imm0 >= 124 && imm0 <= 129) || (imm0 >= 135 && imm0 <= 138) ||
          imm0 === 148 || imm0 === 160 || imm0 === 161 || (imm0 >= 167 && imm0 <= 170) ||
          imm0 === 192 || imm0 === 193 || (imm0 >= 199 && imm0 <= 202) ||
          imm0 === 224 || imm0 === 225 || imm0 === 227 ||
          imm0 === 236 || imm0 === 237 || imm0 === 239 ||
          (imm0 >= 248 && imm0 <= 255) || (imm0 >= 257 && imm0 <= 260)) {
        pop(1); push(VALTYPE_V128);
      } else if (imm0 === 11 || (imm0 >= 88 && imm0 <= 91)) {
        pop(2);
      } else if (imm0 === 12) {
        push(VALTYPE_V128);
      } else if (imm0 === 21 || imm0 === 22 || imm0 === 23 || imm0 === 24 || imm0 === 25 || imm0 === 26 ||
                 imm0 === 83 || imm0 === 99 || imm0 === 100 || imm0 === 131 || imm0 === 132 ||
                 imm0 === 163 || imm0 === 164 || imm0 === 195 || imm0 === 196) {
        pop(1); push(VALTYPE_I32);
      } else if (imm0 === 27) {
        pop(1); push(VALTYPE_I64);
      } else if (imm0 === 28) {
        pop(1); push(VALTYPE_F32);
      } else if (imm0 === 29) {
        pop(1); push(VALTYPE_F64);
      } else if (imm0 === 82 || (imm0 >= 261 && imm0 <= 268) || imm0 === 275) {
        pop(3); push(VALTYPE_V128);
      } else {
        pop(2); push(VALTYPE_V128);
      }
      break;
    }
    case 0xfe: { // atomics
      if (imm0 === 0x00) { pop(2); push(VALTYPE_I32); } // memory.atomic.notify
      else if (imm0 === 0x01 || imm0 === 0x02) { pop(3); push(VALTYPE_I32); } // memory.atomic.wait32/64
      else if (imm0 === 0x03) { /* atomic.fence */ }
      else if (imm0 >= 0x10 && imm0 <= 0x16) { pop(1); push((imm0 === 0x11 || imm0 >= 0x14) ? VALTYPE_I64 : VALTYPE_I32); }
      else if (imm0 >= 0x17 && imm0 <= 0x1d) { pop(2); }
      else if (imm0 >= 0x1e && imm0 <= 0x47) { pop(2); push(((imm0 - 0x1e) % 7 === 1 || (imm0 - 0x1e) % 7 >= 4) ? VALTYPE_I64 : VALTYPE_I32); }
      else if (imm0 >= 0x48 && imm0 <= 0x4e) { pop(3); push((imm0 === 0x49 || imm0 >= 0x4c) ? VALTYPE_I64 : VALTYPE_I32); }
      break;
    }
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
      else if (imm0 === 8 || imm0 === 10 || imm0 === 11 || imm0 === 12 || imm0 === 14 || imm0 === 17) { pop(3); }
      else if (imm0 === 15) { pop(2); push(VALTYPE_I32); }
      else if (imm0 === 16) { push(VALTYPE_I32); }
      break;
  }
  return 'ok';
}

function parseSections(buf) {
  const sections = [];
  let pos = 8;
  while (pos < buf.length) {
    const start = pos;
    const id = buf[pos++];
    let size;
    [size, pos] = readUleb(buf, pos);
    sections.push({id, start, dataStart: pos, dataEnd: pos + size, end: pos + size});
    pos += size;
  }
  return sections;
}

function typeSig(ft) {
  return ft.params.join(',') + '>' + ft.results.join(',');
}

// Rewrite a single tainted function body with operand stack spill support for -O2/-O3 code.
function rewriteFunctionBody(
  buf, bodyStart, bodyEnd, funcType, allFuncTypes, types, globalTypes, taintedSet, taintedSigs, syscallFuncIdx, asyncGlobalIdx, tagParamTypes, fuelGlobalIdx,
) {
  let pos = bodyStart;
  let localDeclCount;
  [localDeclCount, pos] = readUleb(buf, pos);
  const origLocals = [];
  const allLocalTypes = [...funcType.params];
  for (let i = 0; i < localDeclCount; ++i) {
    let cnt; [cnt, pos] = readUleb(buf, pos);
    const t = buf[pos++];
    origLocals.push({count: cnt, type: t});
    for (let k = 0; k < cnt; ++k) allLocalTypes.push(t);
  }
  const codeStart = pos;
  const codeEnd = bodyEnd - 1;

  // Linear scan: identify suspendable calls, structured control blocks, and exact operand stack
  // contents BEFORE each suspendable call so we can spill/restore them cleanly.
  const instrs = [];
  let siteCount = 0;
  let hasIndirectSite = false;
  let hasLoop = false;
  let p = codeStart;
  while (p < codeEnd) {
    const start = p;
    const st = stepInstr(buf, p);
    let siteId = 0;
    if (st.op === 0x03) hasLoop = true;
    if (st.op === 0x10 && taintedSet.has(st.callTarget ?? st.imm0)) {
      siteId = ++siteCount;
    } else if (st.op === 0x11 && taintedSigs.has(typeSig(types[st.imm0]))) {
      siteId = ++siteCount;
      hasIndirectSite = true;
    }
    instrs.push({op: st.op, start, end: st.next, imm0: st.imm0, blockType: st.blockType, siteId, fuelSiteId: 0, spillTypes: null});
    p = st.next;
  }
  if (siteCount === 0 && !(fuelGlobalIdx >= 0 && hasLoop)) return buf.subarray(bodyStart, bodyEnd);

  // Track block nesting & which sites lie inside each block + lightweight operand type stack.
  const blockStack = [];
  const blockSites = new Map();
  const elseSites = new Map();
  const tryCatches = new Map(); // tryIdx -> [{tag, params, sites: Set}]
  const valStack = [];
  const stackFrames = []; // [{baseDepth, results, unreachable}]
  let unreachable = false;

  const blockResults = bt => {
    if (bt === 0x40) return [];
    if (bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c || bt === 0x7b) return [bt];
    return types[bt]?.results ?? [];
  };

  let maxSpillI32 = 0, maxSpillI64 = 0, maxSpillF32 = 0, maxSpillF64 = 0, maxSpillV128 = 0;
  let maxArgI32 = 0, maxArgI64 = 0, maxArgF32 = 0, maxArgF64 = 0, maxArgV128 = 0;

  const isNumType = t => t === VALTYPE_I32 || t === VALTYPE_I64 || t === VALTYPE_F32 || t === VALTYPE_F64 || t === VALTYPE_V128;
  let hasV128 = allLocalTypes.includes(VALTYPE_V128) || funcType.results.includes(VALTYPE_V128);
  let unsafeBlockStack = !allLocalTypes.every(isNumType) || !funcType.results.every(isNumType);
  for (let i = 0; i < instrs.length; ++i) {
    const ins = instrs[i];
    if (ins.op === 0xfd) hasV128 = true;
    if (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04 || ins.op === 0x06 || ins.op === 0x1f) {
      if (ins.op === 0x04 && !unreachable) valStack.pop(); // if condition
      let bParams = [];
      let bResults = [];
      if (ins.blockType === 0x40) {
        bResults = [];
      } else if (isNumType(ins.blockType)) {
        bResults = [ins.blockType];
      } else if (ins.blockType >= 0 && types[ins.blockType]) {
        bParams = types[ins.blockType].params;
        bResults = types[ins.blockType].results;
        if (!bParams.every(isNumType) || !bResults.every(isNumType)) unsafeBlockStack = true;
      } else {
        unsafeBlockStack = true;
      }
      if (!unreachable && bParams.length > 0) {
        valStack.length = Math.max(0, valStack.length - bParams.length);
      }
      const baseDepth = valStack.length;
      const s = new Set();
      blockSites.set(i, s);
      blockStack.push({idx: i, op: ins.op, inElse: false, inCatchAll: false, curCatchSet: null, sites: s, elseSet: null, entryDepth: unreachable ? 0 : baseDepth, bParamCount: bParams.length, outerUnreachable: unreachable});
      stackFrames.push({baseDepth, params: bParams, results: bResults, outerUnreachable: unreachable});
      if (!unreachable && bParams.length > 0) {
        for (const pt of bParams) valStack.push(pt);
      }
    } else if (ins.op === 0x05) {
      const top = blockStack[blockStack.length - 1];
      top.inElse = true;
      top.elseSet = new Set();
      elseSites.set(top.idx, top.elseSet);
      const sf = stackFrames[stackFrames.length - 1];
      valStack.length = sf.baseDepth;
      unreachable = sf.outerUnreachable;
      if (!unreachable && sf.params.length > 0) {
        for (const pt of sf.params) valStack.push(pt);
      }
    } else if (ins.op === 0x07 || ins.op === 0x19) { // catch / catch_all
      const top = blockStack[blockStack.length - 1];
      const sf = stackFrames[stackFrames.length - 1];
      valStack.length = sf.baseDepth;
      unreachable = sf.outerUnreachable;
      if (ins.op === 0x07) {
        const tagParams = tagParamTypes?.[ins.imm0] ?? [VALTYPE_I32];
        const canInstrumentCatch = tagParams.length <= 1 && tagParams.every(isNumType);
        if (canInstrumentCatch) {
          top.inCatchAll = false;
          const cs = new Set();
          top.curCatchSet = cs;
          let arr = tryCatches.get(top.idx);
          if (!arr) { arr = []; tryCatches.set(top.idx, arr); }
          arr.push({tag: ins.imm0, params: tagParams, sites: cs});
        } else {
          top.inCatchAll = true;
          top.curCatchSet = null;
        }
        if (!unreachable) {
          for (const pt of tagParams) valStack.push(pt);
        }
      } else {
        top.inCatchAll = true;
        top.curCatchSet = null;
      }
    } else if (ins.op === 0x0b || ins.op === 0x18) { // end or delegate (closes try)
      const closed = blockStack.pop();
      if (fuelGlobalIdx >= 0 && closed.op === 0x03 && closed.sites.size === 0 &&
          closed.entryDepth === 0 && closed.bParamCount === 0 &&
          !closed.outerUnreachable && !blockStack.some(b => b.inCatchAll)) {
        // Loop contains no suspendable syscall sites: inject a fuel-yield site at the loop header
        // so zero-syscall spinlocks and long pure-compute loops still preempt cleanly!
        const fsid = ++siteCount;
        instrs[closed.idx].fuelSiteId = fsid;
        closed.sites.add(fsid);
        for (const b of blockStack) {
          if (b.inElse) b.elseSet.add(fsid);
          else b.sites.add(fsid);
          if (b.curCatchSet) b.curCatchSet.add(fsid);
        }
      }
      if (closed.entryDepth > 0 && ((closed.sites?.size ?? 0) > 0 || (closed.elseSet?.size ?? 0) > 0)) {
        unsafeBlockStack = true;
      }
      const sf = stackFrames.pop();
      valStack.length = sf.baseDepth;
      for (const r of sf.results) valStack.push(r);
      unreachable = sf.outerUnreachable;
    } else {
      if (ins.siteId) {
        if (unreachable || blockStack.some(b => b.inCatchAll)) {
          // Calls inside unreachable code or catch_all cleanup handlers are not
          // rewindable sites; leave them uninstrumented without aborting the enclosing try body!
          ins.siteId = 0;
          if (unreachable) ins.unreachable = true;
        } else {
        for (const b of blockStack) {
          if (b.inElse) b.elseSet.add(ins.siteId);
          else b.sites.add(ins.siteId);
          if (b.curCatchSet) b.curCatchSet.add(ins.siteId);
        }
        const isIndirect = ins.op === 0x11;
        const ft = isIndirect ? types[ins.imm0] : allFuncTypes[ins.imm0];
        if (!ft || ft.results.length > 1 || !ft.params.every(isNumType) || !ft.results.every(isNumType)) {
          unsafeBlockStack = true;
        }
        const callArgTypes = ft ? (isIndirect ? [...ft.params, VALTYPE_I32] : ft.params) : [];
        const spillCount = Math.max(0, valStack.length - callArgTypes.length);
        ins.spillTypes = valStack.slice(0, spillCount);
        // Count max spill & arg locals needed per type
        let si32 = 0, si64 = 0, sf32 = 0, sf64 = 0, sv128 = 0;
        for (const t of ins.spillTypes) {
          if (!isNumType(t)) unsafeBlockStack = true;
          else if (t === VALTYPE_I32) si32++; else if (t === VALTYPE_I64) si64++;
          else if (t === VALTYPE_F32) sf32++; else if (t === VALTYPE_F64) sf64++;
          else sv128++;
        }
        if (si32 > maxSpillI32) maxSpillI32 = si32;
        if (si64 > maxSpillI64) maxSpillI64 = si64;
        if (sf32 > maxSpillF32) maxSpillF32 = sf32;
        if (sf64 > maxSpillF64) maxSpillF64 = sf64;
        if (sv128 > maxSpillV128) maxSpillV128 = sv128;

        if (spillCount > 0) {
          let ai32 = 0, ai64 = 0, af32 = 0, af64 = 0, av128 = 0;
          for (const t of callArgTypes) {
            if (!isNumType(t)) unsafeBlockStack = true;
            else if (t === VALTYPE_I32) ai32++; else if (t === VALTYPE_I64) ai64++;
            else if (t === VALTYPE_F32) af32++; else if (t === VALTYPE_F64) af64++;
            else av128++;
          }
          if (ai32 > maxArgI32) maxArgI32 = ai32;
          if (ai64 > maxArgI64) maxArgI64 = ai64;
          if (af32 > maxArgF32) maxArgF32 = af32;
          if (af64 > maxArgF64) maxArgF64 = af64;
          if (av128 > maxArgV128) maxArgV128 = av128;
        }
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
  const spillPools = {[VALTYPE_I32]: [], [VALTYPE_I64]: [], [VALTYPE_F32]: [], [VALTYPE_F64]: [], [VALTYPE_V128]: []};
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
  addSpills(VALTYPE_V128, maxSpillV128);
  let indirectIdxLocal = -1;
  if (hasIndirectSite) {
    indirectIdxLocal = savedLocalTypes.length;
    savedLocalTypes.push(VALTYPE_I32);
  }

  let nextExtra = savedLocalTypes.length;
  const siteLocal = nextExtra++;
  const spLocal = nextExtra++;
  const retI32 = nextExtra++;
  const retI64 = nextExtra++;
  const retF32 = nextExtra++;
  const retF64 = nextExtra++;
  const retV128 = hasV128 ? nextExtra++ : -1;
  const argPools = {[VALTYPE_I32]: [], [VALTYPE_I64]: [], [VALTYPE_F32]: [], [VALTYPE_F64]: [], [VALTYPE_V128]: []};
  for (let k = 0; k < maxArgI32; ++k) argPools[VALTYPE_I32].push(nextExtra++);
  for (let k = 0; k < maxArgI64; ++k) argPools[VALTYPE_I64].push(nextExtra++);
  for (let k = 0; k < maxArgF32; ++k) argPools[VALTYPE_F32].push(nextExtra++);
  for (let k = 0; k < maxArgF64; ++k) argPools[VALTYPE_F64].push(nextExtra++);
  for (let k = 0; k < maxArgV128; ++k) argPools[VALTYPE_V128].push(nextExtra++);
  const retHolder = t => t === VALTYPE_I32 ? retI32 : t === VALTYPE_I64 ? retI64 : t === VALTYPE_F32 ? retF32 : t === VALTYPE_V128 ? retV128 : retF64;

  const out = [];
  const extraDecls = [];
  if (maxSpillI32) extraDecls.push({count: maxSpillI32, type: VALTYPE_I32});
  if (maxSpillI64) extraDecls.push({count: maxSpillI64, type: VALTYPE_I64});
  if (maxSpillF32) extraDecls.push({count: maxSpillF32, type: VALTYPE_F32});
  if (maxSpillF64) extraDecls.push({count: maxSpillF64, type: VALTYPE_F64});
  if (maxSpillV128) extraDecls.push({count: maxSpillV128, type: VALTYPE_V128});
  if (hasIndirectSite) extraDecls.push({count: 1, type: VALTYPE_I32}); // indirectIdxLocal
  extraDecls.push({count: 3, type: VALTYPE_I32}); // siteLocal, spLocal, retI32
  extraDecls.push({count: 1, type: VALTYPE_I64}); // retI64
  extraDecls.push({count: 1, type: VALTYPE_F32}); // retF32
  extraDecls.push({count: 1, type: VALTYPE_F64}); // retF64
  if (hasV128) extraDecls.push({count: 1, type: VALTYPE_V128}); // retV128
  if (maxArgI32) extraDecls.push({count: maxArgI32, type: VALTYPE_I32});
  if (maxArgI64) extraDecls.push({count: maxArgI64, type: VALTYPE_I64});
  if (maxArgF32) extraDecls.push({count: maxArgF32, type: VALTYPE_F32});
  if (maxArgF64) extraDecls.push({count: maxArgF64, type: VALTYPE_F64});
  if (maxArgV128) extraDecls.push({count: maxArgV128, type: VALTYPE_V128});

  writeUleb(out, origLocals.length + extraDecls.length);
  for (const d of origLocals) { writeUleb(out, d.count); out.push(d.type); }
  for (const d of extraDecls) { writeUleb(out, d.count); out.push(d.type); }

  function emitAsyncBase() { emitGlobalGet(out, asyncGlobalIdx); }

  function emitUnwindReturn(siteId) {
    let unwindDepth = 1 + ctrlStack.length + (topGuardOpen ? 1 : 0);
    for (let j = 0; j < ctrlStack.length; ++j) {
      if (ctrlStack[j].guardOpen) unwindDepth++;
    }
    emitAsyncBase();
    emitLoad(out, VALTYPE_I32, 0);
    emitI32Const(out, 1);
    out.push(0x46); // i32.eq
    out.push(0x04, 0x40); // if (void)
    emitI32Const(out, siteId);
    emitLocalSet(out, siteLocal);
    out.push(0x0c); // br $unwind
    writeUleb(out, unwindDepth);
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

  if (unsafeBlockStack || siteCount === 0) return buf.subarray(bodyStart, bodyEnd);
  for (let i = 0; i < instrs.length; ++i) {
    const ins = instrs[i];
    if ((ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04 || ins.op === 0x06 || ins.op === 0x1f) && ins.blockType !== 0x40 &&
        ((blockSites.get(i)?.size ?? 0) > 0 || (elseSites.get(i)?.size ?? 0) > 0)) {
      if (blockResults(ins.blockType).length > 1) return buf.subarray(bodyStart, bodyEnd);
      const isValType = ins.blockType === 0x7f || ins.blockType === 0x7e || ins.blockType === 0x7d || ins.blockType === 0x7c || ins.blockType === 0x7b;
      if (!isValType && types[ins.blockType] && types[ins.blockType].params.length > 0) {
        return buf.subarray(bodyStart, bodyEnd);
      }
    }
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
    let extra = 0;
    for (let d = 0; d <= depth; ++d) {
      const idx = ctrlStack.length - 1 - d;
      if (idx >= 0) {
        if (ctrlStack[idx].guardOpen) extra++;
      } else {
        if (topGuardOpen) extra++;
        extra++; // skip outer $unwind block
      }
    }
    return depth + extra;
  }

  function emitTryTableHeader(ins) {
    let pos = ins.start;
    out.push(buf[pos++]); // 0x1f
    const bt = buf[pos];
    if (bt === 0x40 || bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c || bt === 0x7b || bt === 0x69) {
      out.push(buf[pos++]);
    } else {
      const btStart = pos;
      [, pos] = readSleb(buf, pos);
      for (let k = btStart; k < pos; ++k) out.push(buf[k]);
    }
    let n; [n, pos] = readUleb(buf, pos);
    writeUleb(out, n);
    for (let ci = 0; ci < n; ++ci) {
      const kind = buf[pos++];
      out.push(kind);
      if (kind === 0 || kind === 1) {
        let tag, lbl;
        [tag, pos] = readUleb(buf, pos);
        [lbl, pos] = readUleb(buf, pos);
        writeUleb(out, tag);
        writeUleb(out, adjustBranchDepth(lbl));
      } else {
        let lbl;
        [lbl, pos] = readUleb(buf, pos);
        writeUleb(out, adjustBranchDepth(lbl));
      }
    }
  }

  out.push(0x02, 0x40); // block $unwind (void)

  for (let i = 0; i < instrs.length; ++i) {
    const ins = instrs[i];
    const hasSitesHere = (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04 || ins.op === 0x06 || ins.op === 0x1f) &&
      ((blockSites.get(i)?.size ?? 0) > 0 || (elseSites.get(i)?.size ?? 0) > 0);

    if (ins.op === 0x04 && hasSitesHere) {
      const bres = blockResults(ins.blockType);
      const resType = bres.length === 1 ? bres[0] : 0;
      emitLocalSet(out, retI32);
      closeGuard();
      emitLocalGet(out, siteLocal);
      out.push(0x45);
      out.push(0x04, VALTYPE_I32);
      emitLocalGet(out, retI32);
      out.push(0x05);
      emitSiteInSet(blockSites.get(i));
      out.push(0x0b);
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      ctrlStack.push({op: 0x04, hasSites: true, guardOpen: false, inCatch: false, resType});
      continue;
    }

    if ((ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x06 || ins.op === 0x1f) && hasSitesHere) {
      const bres = blockResults(ins.blockType);
      const resType = bres.length === 1 ? bres[0] : 0;
      closeGuard();
      if (ins.op === 0x1f) emitTryTableHeader(ins);
      else for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      ctrlStack.push({op: ins.op, hasSites: true, guardOpen: false, inCatch: false, resType});
      if (ins.op === 0x03 && ins.fuelSiteId && fuelGlobalIdx >= 0) {
        // Loop-header fuel decrement & yield site (empty operand stack at loop entry).
        openGuard();
        emitGlobalGet(out, fuelGlobalIdx);
        emitI32Const(out, 1);
        out.push(0x6b); // i32.sub
        out.push(0x24); writeUleb(out, fuelGlobalIdx); // global.set $fuel
        emitGlobalGet(out, fuelGlobalIdx);
        out.push(0x45); // i32.eqz
        out.push(0x04, 0x40); // if (fuel == 0)
        emitI32Const(out, LOOP_FUEL_BUDGET);
        out.push(0x24); writeUleb(out, fuelGlobalIdx); // global.set $fuel
        out.push(0x42); writeSleb(out, NR_VMIA_FUEL_YIELD);
        for (let z = 0; z < 6; ++z) emitConstZero(out, VALTYPE_I64);
        out.push(0x10); writeUleb(out, syscallFuncIdx);
        out.push(0x1a); // drop
        out.push(0x0b); // end if (fuel == 0)
        closeGuard();

        // Rewind path for fuelSiteId
        emitLocalGet(out, siteLocal);
        emitI32Const(out, ins.fuelSiteId);
        out.push(0x46); // i32.eq
        out.push(0x04, 0x40); // if (siteLocal == fuelSiteId)
        emitAsyncBase();
        emitI32Const(out, 0);
        emitStore(out, VALTYPE_I32, 0);
        emitI32Const(out, 0);
        emitLocalSet(out, siteLocal);
        out.push(0x0b); // end if

        emitUnwindReturn(ins.fuelSiteId);
      }
      if (ins.op === 0x06) {
        const catches = tryCatches.get(i);
        if (catches) {
          for (const c of catches) {
            if (c.sites.size === 0) continue;
            emitSiteInSet(c.sites);
            out.push(0x04, 0x40); // if (siteLocal in catchSites)
            for (const pt of c.params) emitConstZero(out, pt);
            out.push(0x08); // throw <tag>
            writeUleb(out, c.tag);
            out.push(0x0b); // end if
          }
        }
      }
      continue;
    }

    if (ins.op === 0x02 || ins.op === 0x03 || ins.op === 0x04 || ins.op === 0x06 || ins.op === 0x1f) {
      const inPureBlock = ctrlStack.some(b => !b.hasSites || b.inCatch);
      if (!inPureBlock) openGuard();
      if (ins.op === 0x1f) emitTryTableHeader(ins);
      else for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      ctrlStack.push({op: ins.op, hasSites: false, guardOpen: false, inCatch: false, resType: 0});
      continue;
    }

    if (ins.op === 0x05) {
      const top = ctrlStack[ctrlStack.length - 1];
      if (top.hasSites) {
        if (top.resType) {
          if (top.guardOpen) {
            emitLocalSet(out, retHolder(top.resType));
            closeGuard();
            emitLocalGet(out, retHolder(top.resType));
          } else {
            emitConstZero(out, top.resType);
          }
        } else {
          closeGuard();
        }
      }
      out.push(0x05);
      continue;
    }

    if (ins.op === 0x07 || ins.op === 0x19) { // catch / catch_all
      const top = ctrlStack[ctrlStack.length - 1];
      if (top.hasSites) {
        if (top.resType) {
          if (top.guardOpen) {
            emitLocalSet(out, retHolder(top.resType));
            closeGuard();
            emitLocalGet(out, retHolder(top.resType));
          } else {
            emitConstZero(out, top.resType);
          }
        } else {
          closeGuard();
        }
      }
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      if (ins.op === 0x07 && top.hasSites) {
        const tagParams = tagParamTypes?.[ins.imm0] ?? [VALTYPE_I32];
        if (tagParams.length <= 1 && tagParams.every(isNumType)) {
          top.inCatch = false;
          if (tagParams.length === 1) {
            emitLocalSet(out, retHolder(tagParams[0]));
            openGuard();
            emitLocalGet(out, retHolder(tagParams[0]));
          }
        } else {
          top.inCatch = true;
        }
      } else {
        top.inCatch = true;
      }
      continue;
    }

    if (ins.op === 0x0b) {
      const top = ctrlStack[ctrlStack.length - 1];
      if (top.hasSites && !top.inCatch) {
        if (top.resType) {
          if (top.guardOpen) {
            emitLocalSet(out, retHolder(top.resType));
            closeGuard();
            emitLocalGet(out, retHolder(top.resType));
          } else {
            emitConstZero(out, top.resType);
          }
        } else {
          closeGuard();
        }
      }
      out.push(0x0b);
      ctrlStack.pop();
      if (top.resType) {
        emitLocalSet(out, retHolder(top.resType));
        openGuard();
        emitLocalGet(out, retHolder(top.resType));
      }
      continue;
    }

    if (ins.op === 0x18) { // delegate <depth>: closes the try block and targets enclosing depth
      const top = ctrlStack[ctrlStack.length - 1];
      if (top.hasSites) closeGuard();
      ctrlStack.pop();
      let [depth] = readUleb(buf, ins.start + 1);
      out.push(0x18);
      writeUleb(out, adjustBranchDepth(depth));
      continue;
    }

    if (ins.siteId) {
      openGuard(); // ensure 0-arg calls (like fork() / getpid()) are STILL guarded on rewind!
      const isIndirect = ins.op === 0x11;
      const calleeType = isIndirect ? types[ins.imm0] : allFuncTypes[ins.imm0];
      const callArgTypes = isIndirect ? [...calleeType.params, VALTYPE_I32] : calleeType.params;
      const hasRet = calleeType.results.length === 1;
      const retType = hasRet ? calleeType.results[0] : 0;
      const spills = ins.spillTypes || [];

      // Assign specific local indices for each spilled value (in bottom-to-top stack order)
      const spillAssign = [];
      if (spills.length > 0) {
        const used = {[VALTYPE_I32]: 0, [VALTYPE_I64]: 0, [VALTYPE_F32]: 0, [VALTYPE_F64]: 0, [VALTYPE_V128]: 0};
        for (const t of spills) spillAssign.push(spillPools[t][used[t]++]);
        // Pop call args first (top-to-bottom), then pop spilled values (top-to-bottom),
        // then push call args back (bottom-to-top) and execute the call with an empty outer stack!
        const argAssign = [];
        const argUsed = {[VALTYPE_I32]: 0, [VALTYPE_I64]: 0, [VALTYPE_F32]: 0, [VALTYPE_F64]: 0, [VALTYPE_V128]: 0};
        for (const t of callArgTypes) argAssign.push(argPools[t][argUsed[t]++]);
        for (let k = argAssign.length - 1; k >= 0; --k) emitLocalSet(out, argAssign[k]);
        for (let k = spillAssign.length - 1; k >= 0; --k) emitLocalSet(out, spillAssign[k]);
        for (let k = 0; k < argAssign.length; ++k) emitLocalGet(out, argAssign[k]);
      }

      // Normal call inside open guard:
      if (isIndirect) { out.push(0x22); writeUleb(out, indirectIdxLocal); } // local.tee indirectIdxLocal
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      if (hasRet) emitLocalSet(out, retHolder(retType));
      closeGuard();

      // Rewind path for this siteId:
      emitLocalGet(out, siteLocal);
      emitI32Const(out, ins.siteId);
      out.push(0x46);
      out.push(0x04, 0x40);
      if (!isIndirect && ins.imm0 === syscallFuncIdx) {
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
        // Post-rewind signal delivery / SA_RESTART hook on the live rewound Wasm stack!
        emitAsyncBase();
        emitLoad(out, VALTYPE_I32, 16);
        out.push(0x04, 0x40); // if (asyncBase[16] != 0)
        emitAsyncBase();
        emitI32Const(out, 0);
        emitStore(out, VALTYPE_I32, 16);
        out.push(0x42); writeSleb(out, 0x564d0004); // NR_VMIA_POST_REWIND
        if (hasRet && retType === VALTYPE_I64) emitLocalGet(out, retHolder(retType));
        else emitConstZero(out, VALTYPE_I64);
        for (let z = 0; z < 5; ++z) emitConstZero(out, VALTYPE_I64);
        for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
        if (hasRet) emitLocalSet(out, retHolder(retType));
        out.push(0x0b);
      } else {
        emitI32Const(out, 0);
        emitLocalSet(out, siteLocal);
        for (const pt of calleeType.params) emitConstZero(out, pt);
        if (isIndirect) emitLocalGet(out, indirectIdxLocal);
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

    const inPureBlock = ctrlStack.some(b => !b.hasSites || b.inCatch);
    if (!inPureBlock) openGuard();
    if (ins.op === 0x09 || ins.op === 0x0c || ins.op === 0x0d) {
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

  if (topGuardOpen && funcType.results.length > 0) out.push(0x0f); // return fallthrough value inside guard
  closeGuard();
  for (const rt of funcType.results) emitConstZero(out, rt);
  out.push(0x0f); // normal return (skips shared unwind epilogue)
  out.push(0x0b); // end block $unwind

  // Single shared unwind epilogue: save orig locals + spill locals + siteLocal once per function
  emitAsyncBase();
  emitLoad(out, VALTYPE_I32, 4);
  emitLocalSet(out, spLocal);
  {
    let off = 0;
    for (let li = 0; li < savedLocalTypes.length; ++li) {
      const t = savedLocalTypes[li];
      emitLocalGet(out, spLocal);
      emitLocalGet(out, li);
      emitStore(out, t, off);
      off += valSize(t);
    }
    emitLocalGet(out, spLocal);
    emitLocalGet(out, siteLocal);
    emitStore(out, VALTYPE_I32, off);
    off += 4;
    emitAsyncBase();
    emitLocalGet(out, spLocal);
    emitI32Const(out, off);
    out.push(0x6a); // i32.add
    emitStore(out, VALTYPE_I32, 4);
  }
  for (const rt of funcType.results) emitConstZero(out, rt);
  out.push(0x0f); // return
  out.push(0x0b); // end func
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
  let lc; [lc, pos] = readUleb(buf, pos);
  for (let i = 0; i < lc; ++i) { [, pos] = readUleb(buf, pos); pos++; }
  const out = [];
  for (let k = bodyStart; k < pos; ++k) out.push(buf[k]);
  let p = pos;
  const end = bodyEnd - 1;
  while (p < end) {
    const start = p;
    const st = stepInstr(buf, p);
    if ((st.op === 0x23 || st.op === 0x24) && st.imm0 >= minIdx) {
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

function shiftGlobalRefsInConstExpr(buf, p, out, minIdx) {
  while (buf[p] !== 0x0b) {
    const st = stepInstr(buf, p);
    if (st.op === 0x23 && st.imm0 >= minIdx) {
      out.push(0x23);
      writeUleb(out, st.imm0 + 1);
    } else {
      for (let k = p; k < st.next; ++k) out.push(buf[k]);
    }
    p = st.next;
  }
  out.push(0x0b);
  return p + 1;
}

function shiftGlobalRefsInGlobal(buf, globalSec, minIdx, appendFuel = false) {
  let p = globalSec.dataStart;
  let n; [n, p] = readUleb(buf, p);
  const out = [];
  writeUleb(out, n + (appendFuel ? 1 : 0));
  for (let i = 0; i < n; ++i) {
    out.push(buf[p++], buf[p++]); // valtype, mut
    p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
  }
  if (appendFuel) {
    out.push(VALTYPE_I32, 0x01, 0x41);
    writeSleb(out, LOOP_FUEL_BUDGET);
    out.push(0x0b);
  }
  const hdr = [6];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

function makeFuelOnlyGlobalSection() {
  const out = [];
  writeUleb(out, 1);
  out.push(VALTYPE_I32, 0x01, 0x41);
  writeSleb(out, LOOP_FUEL_BUDGET);
  out.push(0x0b);
  const hdr = [6];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

function collectAddressTakenFuncs(buf, sections) {
  const elemSec = sections.find(s => s.id === 9);
  if (!elemSec) return new Set();
  const taken = new Set();
  let p = elemSec.dataStart;
  let n; [n, p] = readUleb(buf, p);
  const skipConstExpr = () => {
    while (p < elemSec.end) {
      const op = buf[p++];
      if (op === 0x0b) return;
      if (op === 0x41 || op === 0x23) { [, p] = readSleb(buf, p); }
      else if (op === 0x42) { p = readSleb64Skip(buf, p); }
      else if (op === 0x43) p += 4;
      else if (op === 0x44) p += 8;
      else if (op === 0xd2) { let f; [f, p] = readUleb(buf, p); taken.add(f); }
      else if (op === 0xd0) { [, p] = readSleb(buf, p); }
      else return;
    }
  };
  for (let i = 0; i < n; ++i) {
    let flags; [flags, p] = readUleb(buf, p);
    if (flags === 0) {
      skipConstExpr();
      let cnt; [cnt, p] = readUleb(buf, p);
      for (let k = 0; k < cnt; ++k) { let f; [f, p] = readUleb(buf, p); taken.add(f); }
    } else if (flags === 1 || flags === 3) {
      p++; // elemkind
      let cnt; [cnt, p] = readUleb(buf, p);
      for (let k = 0; k < cnt; ++k) { let f; [f, p] = readUleb(buf, p); taken.add(f); }
    } else if (flags === 2) {
      [, p] = readUleb(buf, p); // tableidx
      skipConstExpr();
      p++; // elemkind
      let cnt; [cnt, p] = readUleb(buf, p);
      for (let k = 0; k < cnt; ++k) { let f; [f, p] = readUleb(buf, p); taken.add(f); }
    } else if (flags === 4) {
      skipConstExpr();
      let cnt; [cnt, p] = readUleb(buf, p);
      for (let k = 0; k < cnt; ++k) skipConstExpr();
    } else if (flags === 5 || flags === 7) {
      p++; // reftype
      let cnt; [cnt, p] = readUleb(buf, p);
      for (let k = 0; k < cnt; ++k) skipConstExpr();
    } else if (flags === 6) {
      [, p] = readUleb(buf, p); // tableidx
      skipConstExpr();
      p++; // reftype
      let cnt; [cnt, p] = readUleb(buf, p);
      for (let k = 0; k < cnt; ++k) skipConstExpr();
    } else {
      return null; // unknown segment flag: fall back to conservative all-functions
    }
  }
  return taken;
}

function shiftGlobalRefsInElement(buf, elemSec, minIdx) {
  let p = elemSec.dataStart;
  let n; [n, p] = readUleb(buf, p);
  const out = [];
  writeUleb(out, n);
  const copyUleb = () => { let v; [v, p] = readUleb(buf, p); writeUleb(out, v); return v; };
  for (let i = 0; i < n; ++i) {
    const flags = copyUleb();
    if (flags === 0) {
      p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
      const cnt = copyUleb();
      for (let k = 0; k < cnt; ++k) copyUleb();
    } else if (flags === 1 || flags === 3) {
      out.push(buf[p++]); // elemkind
      const cnt = copyUleb();
      for (let k = 0; k < cnt; ++k) copyUleb();
    } else if (flags === 2) {
      copyUleb(); // tableidx
      p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
      out.push(buf[p++]); // elemkind
      const cnt = copyUleb();
      for (let k = 0; k < cnt; ++k) copyUleb();
    } else if (flags === 4) {
      p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
      const cnt = copyUleb();
      for (let k = 0; k < cnt; ++k) p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
    } else if (flags === 5 || flags === 7) {
      out.push(buf[p++]); // reftype
      const cnt = copyUleb();
      for (let k = 0; k < cnt; ++k) p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
    } else if (flags === 6) {
      copyUleb(); // tableidx
      p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
      out.push(buf[p++]); // reftype
      const cnt = copyUleb();
      for (let k = 0; k < cnt; ++k) p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
    } else {
      return buf.subarray(elemSec.start, elemSec.end);
    }
  }
  const hdr = [9];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

function shiftGlobalRefsInData(buf, dataSec, minIdx) {
  let p = dataSec.dataStart;
  let n; [n, p] = readUleb(buf, p);
  const out = [];
  writeUleb(out, n);
  for (let i = 0; i < n; ++i) {
    let flags; [flags, p] = readUleb(buf, p);
    writeUleb(out, flags);
    if (flags === 0) {
      p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
    } else if (flags === 2) {
      let memidx; [memidx, p] = readUleb(buf, p);
      writeUleb(out, memidx);
      p = shiftGlobalRefsInConstExpr(buf, p, out, minIdx);
    }
    let len; [len, p] = readUleb(buf, p);
    writeUleb(out, len);
    for (let k = 0; k < len; ++k) out.push(buf[p++]);
  }
  const hdr = [11];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

function shiftGlobalRefsInExport(buf, exportSec, minIdx) {
  let p = exportSec.dataStart;
  let n; [n, p] = readUleb(buf, p);
  const out = [];
  writeUleb(out, n);
  for (let i = 0; i < n; ++i) {
    let len; [len, p] = readUleb(buf, p);
    writeUleb(out, len);
    for (let k = 0; k < len; ++k) out.push(buf[p++]);
    const kind = buf[p++];
    let idx; [idx, p] = readUleb(buf, p);
    out.push(kind);
    writeUleb(out, (kind === 3 && idx >= minIdx) ? idx + 1 : idx);
  }
  const hdr = [7];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

export function instrumentNativeWasm(bytes, options = {}) {
  // Default mode preserves exact A1 byte-for-byte parity with runtime/engine/wasm_jit/instrument.c
  // for cross-engine VMIAWASM v1 relay (V8 <-> AArch64 JIT <-> x86-64 JIT). Runtime callers
  // (vmia.mjs, wasm_dylink.mjs, preinstrument_wasm.mjs) pass {extended: true} for EH/SIMD128/loop-fuel.
  if (!options.extended && !options.emitMeta && !options.loopFuel && !options.fpCastEmu &&
      options.singleThreaded === undefined) {
    const m = readVmiaMeta(bytes);
    if (!m || !(m.flags & VMIA_META_PRE_INSTRUMENTED)) {
      return instrumentNativeWasmA1(bytes);
    }
  }
  const buf = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  // 0ms fastBypass for offline pre-instrumented modules (marked with VMIA_META_PRE_INSTRUMENTED)
  const fastMeta = readVmiaMeta(buf);
  if (fastMeta && (fastMeta.flags & VMIA_META_PRE_INSTRUMENTED) !== 0) {
    return {
      bytes: buf,
      dynamicAsyncBase: fastMeta.asyncBase === 0,
      asyncBase: fastMeta.asyncBase,
      instrumented: true,
      fpCastEmu: (fastMeta.flags & VMIA_META_HAS_FPCAST_EMU) !== 0,
      singleThreaded: (fastMeta.flags & VMIA_META_SINGLE_THREADED) !== 0,
      hasLoopFuel: (fastMeta.flags & VMIA_META_HAS_LOOP_FUEL) !== 0,
      stats: {
        hasMeta: true, fastBypass: true, preInstrumented: true,
        totalFuncs: 0, rewrittenFuncs: 0, passthroughBytes: 0, totalCodeBytes: 0,
      },
    };
  }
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
        } else if (kind === 4) { // WebAssembly Exception Handling Tag import (attribute + typeidx)
          p++; // attribute (0x00)
          [, p] = readUleb(buf, p);
        }
      }
    } else if (sec.id === 3) {
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        let tidx; [tidx, p] = readUleb(buf, p);
        definedFuncTypeIdxs.push(tidx);
      }
    } else if (sec.id === 6) { // Global section
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        definedGlobalTypes.push(buf[p++]);
        p++; // mutability
        while (buf[p] !== 0x0b) p = stepInstr(buf, p).next;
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

  // Only enable loop-header fuel preemption for multithreaded guests (modules exporting __vmia_thread_entry),
  // unless explicitly overridden by options.loopFuel === false, options.singleThreaded, or vmia.meta SINGLE_THREADED flag.
  let enableLoopFuel = false;
  if (options.loopFuel === false || options.singleThreaded === true || (meta && (meta.flags & VMIA_META_SINGLE_THREADED) !== 0)) {
    enableLoopFuel = false;
  } else if (options.singleThreaded === false) {
    enableLoopFuel = true;
  } else {
    const exportSec0 = sections.find(s => s.id === 7);
    if (exportSec0) {
      let ep = exportSec0.dataStart;
      let ec; [ec, ep] = readUleb(buf, ep);
      for (let ei = 0; ei < ec; ++ei) {
        let nlen; [nlen, ep] = readUleb(buf, ep);
        const name = new TextDecoder().decode(buf.subarray(ep, ep + nlen));
        ep += nlen;
        const kind = buf[ep++];
        [, ep] = readUleb(buf, ep);
        if (kind === 0 && name === '__vmia_thread_entry') { enableLoopFuel = true; break; }
      }
    }
  }

  // Taint analysis: bitset from vmia.meta or fast call + call_indirect opcode scan
  const tainted = new Set([syscallFuncIdx]);
  const taintedSigs = new Set();
  if (options.loopFuel !== false && meta && (meta.flags & 2) && meta.bitset.length > 0) {
    for (let i = 0; i < numDefined; ++i) {
      if ((meta.bitset[i >> 3] >> (i & 7)) & 1) {
        const fidx = numImportedFuncs + i;
        tainted.add(fidx);
        taintedSigs.add(typeSig(allFuncTypes[fidx]));
      }
    }
  } else {
    // Reverse-adjacency BFS worklist: strict O(V + E) instead of O(V * E) fixed-point scan.
    const callersOf = new Map();
    const indirectCallersBySig = new Map();
    const loopSeeds = [];
    for (let i = 0; i < numDefined; ++i) {
      const fidx = numImportedFuncs + i;
      let p = funcBodies[i].bodyStart;
      let lc; [lc, p] = readUleb(buf, p);
      for (let k = 0; k < lc; ++k) { [, p] = readUleb(buf, p); p++; }
      const end = funcBodies[i].bodyEnd - 1;
      let sawLoop = false;
      while (p < end) {
        const st = stepInstr(buf, p);
        if (st.op === 0x03) sawLoop = true;
        if (st.op === 0x10) {
          let list = callersOf.get(st.imm0);
          if (!list) { list = []; callersOf.set(st.imm0, list); }
          list.push(fidx);
        } else if (st.op === 0x11) {
          const sig = typeSig(types[st.imm0]);
          let list = indirectCallersBySig.get(sig);
          if (!list) { list = []; indirectCallersBySig.set(sig, list); }
          list.push(fidx);
        }
        p = st.next;
      }
      if (enableLoopFuel && sawLoop) loopSeeds.push(fidx);
    }
    const addressTaken = collectAddressTakenFuncs(buf, sections);
    const queue = [syscallFuncIdx];
    for (const fidx of loopSeeds) {
      if (!tainted.has(fidx)) {
        tainted.add(fidx);
        queue.push(fidx);
      }
    }
    for (let head = 0; head < queue.length; ++head) {
      const cal = queue[head];
      const callers = callersOf.get(cal);
      if (callers) {
        for (const caller of callers) {
          if (!tainted.has(caller)) {
            tainted.add(caller);
            queue.push(caller);
          }
        }
      }
      if (!addressTaken || addressTaken.has(cal)) {
        const sig = typeSig(allFuncTypes[cal]);
        if (!taintedSigs.has(sig)) {
          taintedSigs.add(sig);
          const icallers = indirectCallersBySig.get(sig);
          if (icallers) {
            for (const caller of icallers) {
              if (!tainted.has(caller)) {
                tainted.add(caller);
                queue.push(caller);
              }
            }
          }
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
  const fuelGlobalIdx = enableLoopFuel ? (numImportedGlobals + 1 + definedGlobalTypes.length) : -1;
  const shiftedGlobalTypes = enableLoopFuel
    ? [...importedGlobalTypes, VALTYPE_I32, ...definedGlobalTypes, VALTYPE_I32]
    : [...importedGlobalTypes, VALTYPE_I32, ...definedGlobalTypes];
  const tagParamTypes = [];
  const tagSec = sections.find(s => s.id === 13);
  if (tagSec) {
    let tp = tagSec.dataStart;
    let tc; [tc, tp] = readUleb(buf, tp);
    for (let ti = 0; ti < tc; ++ti) {
      tp++; // attr (0x00)
      let tidx; [tidx, tp] = readUleb(buf, tp);
      tagParamTypes.push(types[tidx]?.params ?? []);
    }
  }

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
        tainted, taintedSigs, syscallFuncIdx, asyncGlobalIdx, tagParamTypes, fuelGlobalIdx,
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

  // Reassemble all sections in order (appending internal mutable i32 $fuel global at end of section 6 when enableLoopFuel)
  const parts = [buf.subarray(0, 8)];
  let emittedGlobalSec = !enableLoopFuel;
  for (const sec of sections) {
    if (!emittedGlobalSec && sec.id > 6 && sec.id !== 13) {
      parts.push(makeFuelOnlyGlobalSection());
      emittedGlobalSec = true;
    }
    if (options.emitMeta && sec.id === 0) {
      // Drop any stale vmia.meta section when emitting a fresh pre-instrumented vmia.meta
      let p = sec.dataStart;
      let nlen; [nlen, p] = readUleb(buf, p);
      if (nlen === 9 && new TextDecoder().decode(buf.subarray(p, p + 9)) === 'vmia.meta') continue;
    }
    if (sec.id === 2) parts.push(newImportSec);
    else if (sec.id === 4) {
      // Uncap funcref table max so dylink/dlsym runtime trampolines can grow the table.
      let p = sec.dataStart;
      let cnt; [cnt, p] = readUleb(buf, p);
      const tb = [];
      writeUleb(tb, cnt);
      for (let ti = 0; ti < cnt; ++ti) {
        const et = buf[p++];
        const flags = buf[p++];
        let min; [min, p] = readUleb(buf, p);
        if (flags & 1) { [, p] = readUleb(buf, p); }
        tb.push(et, flags & ~1);
        writeUleb(tb, min);
      }
      const hdr = [4];
      writeUleb(hdr, tb.length);
      parts.push(new Uint8Array([...hdr, ...tb]));
    }
    else if (sec.id === 6 && (needGlobalShift || enableLoopFuel)) {
      parts.push(shiftGlobalRefsInGlobal(buf, sec, asyncGlobalIdx, enableLoopFuel));
      emittedGlobalSec = true;
    }
    else if (sec.id === 7 && needGlobalShift) parts.push(shiftGlobalRefsInExport(buf, sec, asyncGlobalIdx));
    else if (sec.id === 9 && needGlobalShift) parts.push(shiftGlobalRefsInElement(buf, sec, asyncGlobalIdx));
    else if (sec.id === 10) parts.push(newCodeSec);
    else if (sec.id === 11 && needGlobalShift) parts.push(shiftGlobalRefsInData(buf, sec, asyncGlobalIdx));
    else parts.push(buf.subarray(sec.start, sec.end));
  }
  if (!emittedGlobalSec) parts.push(makeFuelOnlyGlobalSection());
  if (options.emitMeta) {
    let metaFlags = VMIA_META_NEEDS_ASYNC | VMIA_META_PRE_INSTRUMENTED;
    if (enableLoopFuel) metaFlags |= VMIA_META_HAS_LOOP_FUEL;
    else metaFlags |= VMIA_META_SINGLE_THREADED;
    if (options.fpCastEmu) metaFlags |= VMIA_META_HAS_FPCAST_EMU;
    parts.push(makeVmiaMetaSection(metaFlags, 0));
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
    fpCastEmu: !!options.fpCastEmu,
    singleThreaded: !enableLoopFuel,
    hasLoopFuel: enableLoopFuel,
    stats: {hasMeta: !!meta || !!options.emitMeta, fastBypass: false, preInstrumented: !!options.emitMeta, totalFuncs: numDefined, rewrittenFuncs, passthroughBytes, totalCodeBytes},
  };
}

// ---- A1 byte-identical instrumenter (parity with runtime/engine/wasm_jit/instrument.c) ----
const instrumentNativeWasmA1 = (() => {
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

function readUleb(buf, pos) {
  let val = 0, shift = 0;
  while (true) {
    const b = buf[pos++];
    val |= (b & 0x7f) << shift;
    if ((b & 0x80) === 0) return [val >>> 0, pos];
    shift += 7;
  }
}

function readSleb(buf, pos) {
  let val = 0, shift = 0, b;
  do {
    b = buf[pos++];
    val |= (b & 0x7f) << shift;
    shift += 7;
  } while (b & 0x80);
  if (shift < 32 && (b & 0x40)) val |= (~0 << shift);
  return [val, pos];
}

function readSleb64Skip(buf, pos) {
  while (buf[pos++] & 0x80) {}
  return pos;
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
function stepInstr(buf, pos) {
  const op = buf[pos++];
  let imm0 = -1, imm1 = -1, blockType = 0x40;
  switch (op) {
    case 0x00: case 0x01: case 0x05: case 0x0b: case 0x0f:
    case 0x1a: case 0x1b:
      break;
    case 0x02: case 0x03: case 0x04: case 0x06: { // block, loop, if, try: blocktype
      const bt = buf[pos];
      if (bt === 0x40 || bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c) {
        blockType = bt;
        pos++;
      } else {
        [blockType, pos] = readSleb(buf, pos);
      }
      break;
    }
    case 0x07: case 0x08: case 0x09: case 0x18: { // catch, throw, rethrow, delegate
      [imm0, pos] = readUleb(buf, pos);
      break;
    }
    case 0x0a: case 0x19: // throw_ref, catch_all
      break;
    case 0x1f: { // try_table: blocktype + vec(catch)
      const bt = buf[pos];
      if (bt === 0x40 || bt === 0x7f || bt === 0x7e || bt === 0x7d || bt === 0x7c) {
        blockType = bt;
        pos++;
      } else {
        [blockType, pos] = readSleb(buf, pos);
      }
      let n; [n, pos] = readUleb(buf, pos);
      for (let i = 0; i < n; ++i) {
        const kind = buf[pos++];
        if (kind === 0 || kind === 1) { [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos); }
        else { [, pos] = readUleb(buf, pos); }
      }
      break;
    }
    case 0x0c: case 0x0d: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x0e: { // br_table
      let n;
      [n, pos] = readUleb(buf, pos);
      for (let i = 0; i <= n; ++i) [, pos] = readUleb(buf, pos);
      break;
    }
    case 0x10: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x11: { [imm0, pos] = readUleb(buf, pos); [imm1, pos] = readUleb(buf, pos); break; }
    case 0x1c: { let n; [n, pos] = readUleb(buf, pos); imm0 = n ? buf[pos] : VALTYPE_I32; pos += n; break; }
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
    case 0x25: case 0x26: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x3f: case 0x40: { [imm0, pos] = readUleb(buf, pos); break; }
    case 0x41: { [, pos] = readSleb(buf, pos); break; }
    case 0x42: { pos = readSleb64Skip(buf, pos); break; }
    case 0x43: { pos += 4; break; }
    case 0x44: { pos += 8; break; }
    case 0xfc: {
      [imm0, pos] = readUleb(buf, pos);
      if (imm0 === 8 || imm0 === 10 || imm0 === 12 || imm0 === 14) {
        [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos);
      } else if (imm0 >= 9 && imm0 <= 17) {
        [, pos] = readUleb(buf, pos);
      }
      break;
    }
    case 0xfd: {
      [imm0, pos] = readUleb(buf, pos);
      if (imm0 <= 11 || (imm0 >= 84 && imm0 <= 91)) {
        [, pos] = readUleb(buf, pos); [, pos] = readUleb(buf, pos);
        if (imm0 >= 84 && imm0 <= 91) pos++;
      } else if (imm0 === 12 || imm0 === 13) pos += 16;
      else if (imm0 >= 21 && imm0 <= 34) pos++;
      break;
    }
    default: {
      if (op >= 0x28 && op <= 0x3e) {
        [, pos] = readUleb(buf, pos);
        [, pos] = readUleb(buf, pos);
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
  const sections = [];
  let pos = 8;
  while (pos < buf.length) {
    const start = pos;
    const id = buf[pos++];
    let size;
    [size, pos] = readUleb(buf, pos);
    sections.push({id, start, dataStart: pos, dataEnd: pos + size, end: pos + size});
    pos += size;
  }
  return sections;
}

// A function type by structure: two type section entries alike are the same signature to
// call_indirect.
function typeKey(t) {
  return `${t.params.join(',')}>${t.results.join(',')}`;
}

// Rewrite a single tainted function body with operand stack spill support for -O2/-O3 code.
// A suspendable site is a call of a tainted function, or a call_indirect whose signature some
// tainted function has (`suspends.types`), or any call_indirect when the table is open to others
// (`suspends.all`); a call_indirect's target is kept in a saved local, so that the rewind calls the
// same function again.
function rewriteFunctionBody(
  buf, bodyStart, bodyEnd, funcType, allFuncTypes, types, globalTypes, taintedSet, suspends, syscallFuncIdx,
  asyncGlobalIdx,
) {
  let pos = bodyStart;
  let localDeclCount;
  [localDeclCount, pos] = readUleb(buf, pos);
  const origLocals = [];
  const allLocalTypes = [...funcType.params];
  for (let i = 0; i < localDeclCount; ++i) {
    let cnt; [cnt, pos] = readUleb(buf, pos);
    const t = buf[pos++];
    origLocals.push({count: cnt, type: t});
    for (let k = 0; k < cnt; ++k) allLocalTypes.push(t);
  }
  const codeStart = pos;
  const codeEnd = bodyEnd - 1;

  // Linear scan: identify suspendable calls, structured control blocks, and exact operand stack
  // contents BEFORE each suspendable call so we can spill/restore them cleanly.
  const instrs = [];
  let siteCount = 0;
  let indirectSites = 0;
  let hasEh = false;
  let p = codeStart;
  while (p < codeEnd) {
    const start = p;
    const st = stepInstr(buf, p);
    if (st.op === 0x06 || st.op === 0x08 || st.op === 0x0a || st.op === 0x1f) hasEh = true;
    let siteId = 0;
    if (st.op === 0x10 && taintedSet.has(st.callTarget ?? st.imm0)) {
      siteId = ++siteCount;
    } else if (st.op === 0x11 && (suspends.all || suspends.types.has(typeKey(types[st.imm0])))) {
      siteId = ++siteCount;
      indirectSites++;
    }
    instrs.push({op: st.op, start, end: st.next, imm0: st.imm0, blockType: st.blockType, siteId, spillTypes: null});
    p = st.next;
  }
  if (siteCount === 0 || hasEh) return buf.subarray(bodyStart, bodyEnd);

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
      top.inElse = true;
      top.elseSet = new Set();
      elseSites.set(top.idx, top.elseSet);
    } else if (ins.op === 0x0b) {
      blockStack.pop();
    } else if (ins.siteId) {
      for (const b of blockStack) {
        if (b.inElse) b.elseSet.add(ins.siteId);
        else b.sites.add(ins.siteId);
      }
    }
  }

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
        const indirect = ins.op === 0x11;
        const ft = indirect ? types[ins.imm0] : allFuncTypes[ins.imm0];
        const operands = ft.params.length + (indirect ? 1 : 0); // a call_indirect also pops its target
        const spillCount = unreachable ? 0 : Math.max(0, valStack.length - curSpillBase - operands);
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
  // The target of the call_indirect being made, saved with the frame for its rewind.
  const targetLocal = indirectSites ? savedLocalTypes.length : -1;
  if (indirectSites) savedLocalTypes.push(VALTYPE_I32);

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
  if (indirectSites) extraDecls.push({count: 1, type: VALTYPE_I32}); // targetLocal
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
      const rt = (ins.blockType === 0x7f || ins.blockType === 0x7e || ins.blockType === 0x7d || ins.blockType === 0x7c) ? ins.blockType : 0;
      ctrlStack.push({op: 0x04, resultType: rt, hasSites: true, guardOpen: false, spillAssign: bsp});
      continue;
    }

    if ((ins.op === 0x02 || ins.op === 0x03) && hasSitesHere) {
      const wasOpen = ctrlStack.length ? ctrlStack[ctrlStack.length - 1].guardOpen : topGuardOpen;
      const bsp = spillBlockEntry(ins.spillTypes, wasOpen);
      closeGuard();
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      const rt = (ins.blockType === 0x7f || ins.blockType === 0x7e || ins.blockType === 0x7d || ins.blockType === 0x7c) ? ins.blockType : 0;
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
      if (top.spillAssign && top.spillAssign.length > 0) {
        if (top.resultType) emitLocalSet(out, retHolder(top.resultType));
        openGuard();
        for (let k = 0; k < top.spillAssign.length; ++k) {
          emitLocalGet(out, top.spillAssign[k]);
          emitSpillUsed[savedLocalTypes[top.spillAssign[k]]]--;
        }
        if (top.resultType) emitLocalGet(out, retHolder(top.resultType));
      }
      continue;
    }

    if (ins.siteId) {
      openGuard(); // ensure 0-arg calls (like fork() / getpid()) are STILL guarded on rewind!
      const indirect = ins.op === 0x11;
      const calleeType = indirect ? types[ins.imm0] : allFuncTypes[ins.imm0];
      const hasRet = calleeType.results.length === 1;
      const retType = hasRet ? calleeType.results[0] : 0;
      const spills = ins.spillTypes || [];
      if (indirect) emitLocalSet(out, targetLocal); // the target is on top of the arguments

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
      if (indirect) emitLocalGet(out, targetLocal);

      // Normal call inside open guard:
      for (let k = ins.start; k < ins.end; ++k) out.push(buf[k]);
      if (hasRet) emitLocalSet(out, retHolder(retType));
      closeGuard();

      // Rewind path for this siteId:
      emitLocalGet(out, siteLocal);
      emitI32Const(out, ins.siteId);
      out.push(0x46);
      out.push(0x04, 0x40);
      if (!indirect && ins.imm0 === syscallFuncIdx) {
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
        if (indirect) emitLocalGet(out, targetLocal);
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
  let lc; [lc, pos] = readUleb(buf, pos);
  for (let i = 0; i < lc; ++i) { [, pos] = readUleb(buf, pos); pos++; }
  const out = [];
  for (let k = bodyStart; k < pos; ++k) out.push(buf[k]);
  let p = pos;
  const end = bodyEnd - 1;
  while (p < end) {
    const start = p;
    const st = stepInstr(buf, p);
    if ((st.op === 0x23 || st.op === 0x24) && st.imm0 >= minIdx) {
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
  let n; [n, p] = readUleb(buf, p);
  const out = [];
  writeUleb(out, n);
  for (let i = 0; i < n; ++i) {
    let len; [len, p] = readUleb(buf, p);
    writeUleb(out, len);
    for (let k = 0; k < len; ++k) out.push(buf[p++]);
    const kind = buf[p++];
    let idx; [idx, p] = readUleb(buf, p);
    out.push(kind);
    writeUleb(out, (kind === 3 && idx >= minIdx) ? idx + 1 : idx);
  }
  const hdr = [7];
  writeUleb(hdr, out.length);
  return new Uint8Array([...hdr, ...out]);
}

function instrumentNativeWasm(bytes) {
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
  // Whether functions this module cannot see may enter its table (an imported table, or a dynamic
  // library's): then any call_indirect may reach one that suspends.
  let tableImported = false;
  let dynamicTable = false;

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
          tableImported = true;
          p++; const flags = buf[p++]; [, p] = readUleb(buf, p); if (flags & 1) [, p] = readUleb(buf, p);
        } else if (kind === 2) {
          const flags = buf[p++]; [, p] = readUleb(buf, p); if (flags & 1) [, p] = readUleb(buf, p);
        } else if (kind === 3) {
          importedGlobalTypes.push(buf[p++]);
          p++; // mutability
          numImportedGlobals++;
        } else if (kind === 4) { // WebAssembly Exception Handling Tag import (attribute + typeidx)
          p++; // attribute (0x00)
          [, p] = readUleb(buf, p);
        }
      }
    } else if (sec.id === 3) {
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        let tidx; [tidx, p] = readUleb(buf, p);
        definedFuncTypeIdxs.push(tidx);
      }
    } else if (sec.id === 6) { // Global section
      let n; [n, p] = readUleb(buf, p);
      for (let i = 0; i < n; ++i) {
        definedGlobalTypes.push(buf[p++]);
        p++; // mutability
        while (buf[p] !== 0x0b) p = stepInstr(buf, p).next;
        p++; // 0x0b
      }
    } else if (sec.id === 0) {
      let nlen; [nlen, p] = readUleb(buf, p);
      const name = new TextDecoder().decode(buf.subarray(p, p + nlen));
      p += nlen;
      if (name === 'dylink.0' || name === 'dylink') dynamicTable = true;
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

  // Taint analysis: which functions may be on the stack when the guest suspends, the syscall import
  // and every function that may call one, directly or through the table (call_indirect). An
  // indirect call may reach a tainted function of its signature; one whose table others may fill
  // (`indirectAll`) may reach anything. vmia.meta's bitset only adds to what the scan finds: what
  // the runtime unwinds is its own to get right. A worklist over reverse edges: O(V + E).
  const indirectAll = tableImported || dynamicTable;
  const suspendTypes = new Set(); // typeKey of the defined functions that are tainted
  const tainted = new Set();
  {
    const callersOf = new Map();         // callee -> callers (call)
    const indirectCallersOf = new Map(); // typeKey -> callers (call_indirect of that signature)
    const indirectCallers = [];          // every function with a call_indirect
    for (let i = 0; i < numDefined; ++i) {
      const fidx = numImportedFuncs + i;
      let p = funcBodies[i].bodyStart;
      let lc; [lc, p] = readUleb(buf, p);
      for (let k = 0; k < lc; ++k) { [, p] = readUleb(buf, p); p++; }
      const end = funcBodies[i].bodyEnd - 1;
      let indirect = false;
      while (p < end) {
        const st = stepInstr(buf, p);
        if (st.op === 0x10) {
          let list = callersOf.get(st.imm0);
          if (!list) { list = []; callersOf.set(st.imm0, list); }
          list.push(fidx);
        } else if (st.op === 0x11) {
          const key = typeKey(types[st.imm0]);
          let list = indirectCallersOf.get(key);
          if (!list) { list = []; indirectCallersOf.set(key, list); }
          list.push(fidx);
          indirect = true;
        }
        p = st.next;
      }
      if (indirect) indirectCallers.push(fidx);
    }
    const queue = [];
    const taint = f => { if (!tainted.has(f)) { tainted.add(f); queue.push(f); } };
    taint(syscallFuncIdx);
    if (meta && (meta.flags & 2) && meta.bitset.length > 0) {
      for (let i = 0; i < numDefined; ++i) {
        if ((meta.bitset[i >> 3] >> (i & 7)) & 1) taint(numImportedFuncs + i);
      }
    }
    if (indirectAll) for (const f of indirectCallers) taint(f);
    for (let head = 0; head < queue.length; ++head) {
      const f = queue[head];
      for (const caller of callersOf.get(f) ?? []) taint(caller);
      if (f < numImportedFuncs) continue; // an import is never in this module's table
      const key = typeKey(allFuncTypes[f]);
      if (suspendTypes.has(key)) continue;
      suspendTypes.add(key);
      for (const caller of indirectCallersOf.get(key) ?? []) taint(caller);
    }
  }
  const suspends = {types: suspendTypes, all: indirectAll};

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
        tainted, suspends, syscallFuncIdx, asyncGlobalIdx,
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

return instrumentNativeWasm;
})();
