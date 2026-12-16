// Stream-oriented WebAssembly function-pointer cast compatibility pass (fpcast-emu).
//
// Standard POSIX/Linux C libraries (GObject/GTK3 GClassInitFunc, g_signal_connect,
// qsort/GDestroyNotify callbacks, etc.) frequently cast a K-argument C function to an
// M-argument function pointer (M > K) or ignore a return value. On native x86-64/AArch64
// ABIs extra argument registers and unused return registers are harmless, whereas
// WebAssembly's `call_indirect` enforces exact signature equality and traps.
//
// This pass rewrites active table-0 elements into thin thunks sharing one uniform
// `(param i64 * N) -> (result i64)` signature and rewrites `call_indirect` sites in
// functions that contain opcode 0x11. Direct `call` sites and functions without
// `call_indirect` are copied verbatim with zero overhead.

const TYPE_I32 = 0x7f;
const TYPE_I64 = 0x7e;
const TYPE_F32 = 0x7d;
const TYPE_F64 = 0x7c;

function isScalar(t) {
  return t === TYPE_I32 || t === TYPE_I64 || t === TYPE_F32 || t === TYPE_F64;
}

function isIntScalar(t) {
  return t === TYPE_I32 || t === TYPE_I64;
}

// On native x86-64/AArch64 ABIs, integer/pointer args use GP registers while f32/f64 use
// XMM/SIMD registers, so C-ABI function-pointer casts (GTK/GObject/qsort) only occur on
// integer/pointer signatures. Skipping float-bearing signatures keeps C++ math/3D virtual
// methods out of the uniform (i64 * N) -> i64 thunk table and avoids unnecessary Asyncify
// call_indirect taint propagation.
function isEligibleSig(sig, skipFloatSigs) {
  if (!sig || sig.results.length > 1) return false;
  const pred = skipFloatSigs ? isIntScalar : isScalar;
  return sig.params.every(pred) && sig.results.every(pred);
}

class Reader {
  constructor(bytes, pos = 0, end = bytes.length) {
    this.b = bytes;
    this.p = pos;
    this.end = end;
  }
  u8() { return this.b[this.p++]; }
  uleb() {
    let r = 0, s = 0;
    while (true) {
      const x = this.b[this.p++];
      r |= (x & 0x7f) << s;
      if ((x & 0x80) === 0) return r >>> 0;
      s += 7;
    }
  }
  sleb() {
    let r = 0, s = 0, x;
    do {
      x = this.b[this.p++];
      r |= (x & 0x7f) << s;
      s += 7;
    } while ((x & 0x80) !== 0);
    if (s < 32 && (x & 0x40)) r |= (~0 << s);
    return r;
  }
  skipLeb() {
    while ((this.b[this.p++] & 0x80) !== 0) {}
  }
}

function pushUleb(out, v) {
  v = v >>> 0;
  do {
    let x = v & 0x7f;
    v >>>= 7;
    if (v !== 0) x |= 0x80;
    out.push(x);
  } while (v !== 0);
}

function skipMemArg(r) {
  const align = r.uleb();
  if (align >= 64) r.uleb(); // multi-memory index
  r.skipLeb(); // offset
}

function skipInstrOperands(op, r) {
  switch (op) {
    case 0x02: case 0x03: case 0x04: case 0x06: // block, loop, if, try
      r.skipLeb();
      return;
    case 0x07: case 0x08: case 0x09: case 0x18: // catch, throw, rethrow, delegate
    case 0x0c: case 0x0d: case 0x10: // br, br_if, call
    case 0x20: case 0x21: case 0x22: // local.get/set/tee
    case 0x23: case 0x24: // global.get/set
    case 0x25: case 0x26: // table.get/set
    case 0x3f: case 0x40: // memory.size, memory.grow
    case 0xd2: // ref.func
      r.skipLeb();
      return;
    case 0x0e: { // br_table
      const cnt = r.uleb();
      for (let i = 0; i <= cnt; i++) r.skipLeb();
      return;
    }
    case 0x11: // call_indirect
      r.skipLeb();
      r.skipLeb();
      return;
    case 0x1c: { // select t*
      const cnt = r.uleb();
      r.p += cnt;
      return;
    }
    case 0x1f: { // try_table
      r.skipLeb();
      const cnt = r.uleb();
      for (let i = 0; i < cnt; i++) {
        const kind = r.u8();
        if (kind === 0x00 || kind === 0x01) r.skipLeb(); // tag
        r.skipLeb(); // label
      }
      return;
    }
    case 0x41: case 0x42: // i32.const, i64.const
      r.skipLeb();
      return;
    case 0x43: // f32.const
      r.p += 4;
      return;
    case 0x44: // f64.const
      r.p += 8;
      return;
    case 0xd0: // ref.null
      r.skipLeb();
      return;
    case 0xfc: { // saturating trunc, bulk memory, table ops
      const sub = r.uleb();
      if (sub === 8) { r.skipLeb(); r.skipLeb(); } // memory.init
      else if (sub === 9) { r.skipLeb(); } // data.drop
      else if (sub === 10) { r.skipLeb(); r.skipLeb(); } // memory.copy
      else if (sub === 11) { r.skipLeb(); } // memory.fill
      else if (sub === 12) { r.skipLeb(); r.skipLeb(); } // table.init
      else if (sub === 13) { r.skipLeb(); } // elem.drop
      else if (sub === 14) { r.skipLeb(); r.skipLeb(); } // table.copy
      else if (sub === 15 || sub === 16 || sub === 17) { r.skipLeb(); } // table.grow/size/fill
      return;
    }
    case 0xfd: { // SIMD prefix
      const sub = r.uleb();
      if ((sub >= 0 && sub <= 11) || sub === 92 || sub === 93) {
        skipMemArg(r);
      } else if (sub === 12 || sub === 13) { // v128.const, i8x16.shuffle
        r.p += 16;
      } else if (sub >= 21 && sub <= 34) { // extract/replace lane
        r.p += 1;
      } else if (sub >= 84 && sub <= 91) { // v128.load/store lane
        skipMemArg(r);
        r.p += 1;
      }
      return;
    }
    case 0xfe: { // atomic prefix
      const sub = r.uleb();
      if (sub === 0x03) r.u8(); // atomic.fence
      else skipMemArg(r);
      return;
    }
    default:
      if (op >= 0x28 && op <= 0x3e) {
        skipMemArg(r);
      }
  }
}

function buildThunkBody(origFuncIdx, sig, maxArity) {
  const body = [0x00]; // 0 local decl groups
  for (let i = 0; i < sig.params.length; i++) {
    body.push(0x20); // local.get
    pushUleb(body, i);
    const t = sig.params[i];
    if (t === TYPE_I32) {
      body.push(0xa7); // i32.wrap_i64
    } else if (t === TYPE_F32) {
      body.push(0xa7, 0xbe); // i32.wrap_i64, f32.reinterpret_i32
    } else if (t === TYPE_F64) {
      body.push(0xbf); // f64.reinterpret_i64
    }
  }
  body.push(0x10); // call
  pushUleb(body, origFuncIdx);
  if (sig.results.length === 0) {
    body.push(0x42, 0x00); // i64.const 0
  } else {
    const rt = sig.results[0];
    if (rt === TYPE_I32) {
      body.push(0xad); // i64.extend_i32_u
    } else if (rt === TYPE_F32) {
      body.push(0xbc, 0xad); // i32.reinterpret_f32, i64.extend_i32_u
    } else if (rt === TYPE_F64) {
      body.push(0xbd); // i64.reinterpret_f64
    }
  }
  body.push(0x0b); // end
  return body;
}

function rewriteFuncBody(rawBody, types, fpTypeIdx, maxArity, numParams, skipFloatSigs) {
  const r = new Reader(rawBody);
  const localGroupCount = r.uleb();
  const localGroups = [];
  let totalLocals = numParams;
  for (let i = 0; i < localGroupCount; i++) {
    const cnt = r.uleb();
    const vt = r.u8();
    localGroups.push([cnt, vt]);
    totalLocals += cnt;
  }
  const codeStart = r.p;

  // Quick scan: does this body actually have a table-0 eligible call_indirect?
  let maxCallArgs = -1;
  while (r.p < r.end) {
    const op = r.u8();
    if (op === 0x11) {
      const tidx = r.uleb();
      const tbl = r.uleb();
      if (tbl === 0 && tidx < types.length) {
        const sig = types[tidx];
        if (isEligibleSig(sig, skipFloatSigs)) {
          if (sig.params.length > maxCallArgs) maxCallArgs = sig.params.length;
        }
      }
    } else {
      skipInstrOperands(op, r);
    }
  }
  if (maxCallArgs < 0) return null; // No table-0 call_indirect: passthrough

  // Allocate temp locals: 1 i32 for table index + maxCallArgs i64s for marshalled args
  const idxLocal = totalLocals;
  const argLocalBase = totalLocals + 1;
  const out = [];
  const extraGroups = maxCallArgs > 0 ? 2 : 1;
  pushUleb(out, localGroupCount + extraGroups);
  for (const [cnt, vt] of localGroups) {
    pushUleb(out, cnt);
    out.push(vt);
  }
  pushUleb(out, 1);
  out.push(TYPE_I32);
  if (maxCallArgs > 0) {
    pushUleb(out, maxCallArgs);
    out.push(TYPE_I64);
  }

  r.p = codeStart;
  while (r.p < r.end) {
    const instrStart = r.p;
    const op = r.u8();
    if (op === 0x11) {
      const tidx = r.uleb();
      const tbl = r.uleb();
      const sig = tbl === 0 && tidx < types.length ? types[tidx] : null;
      if (isEligibleSig(sig, skipFloatSigs)) {
        // Pop table index
        out.push(0x21); // local.set idxLocal
        pushUleb(out, idxLocal);
        // Pop args in reverse order, converting each to i64
        const k = sig.params.length;
        for (let j = k - 1; j >= 0; j--) {
          const t = sig.params[j];
          if (t === TYPE_I32) {
            out.push(0xad); // i64.extend_i32_u
          } else if (t === TYPE_F32) {
            out.push(0xbc, 0xad); // i32.reinterpret_f32, i64.extend_i32_u
          } else if (t === TYPE_F64) {
            out.push(0xbd); // i64.reinterpret_f64
          }
          out.push(0x21); // local.set
          pushUleb(out, argLocalBase + j);
        }
        // Push N i64 args
        for (let j = 0; j < maxArity; j++) {
          if (j < k) {
            out.push(0x20); // local.get
            pushUleb(out, argLocalBase + j);
          } else {
            out.push(0x42, 0x00); // i64.const 0
          }
        }
        // Push table index & call_indirect uniform fpTypeIdx
        out.push(0x20); // local.get idxLocal
        pushUleb(out, idxLocal);
        out.push(0x11); // call_indirect
        pushUleb(out, fpTypeIdx);
        out.push(0x00); // table 0
        // Convert i64 result back to expected type
        if (sig.results.length === 0) {
          out.push(0x1a); // drop
        } else {
          const rt = sig.results[0];
          if (rt === TYPE_I32) {
            out.push(0xa7); // i32.wrap_i64
          } else if (rt === TYPE_F32) {
            out.push(0xa7, 0xbe); // i32.wrap_i64, f32.reinterpret_i32
          } else if (rt === TYPE_F64) {
            out.push(0xbf); // f64.reinterpret_i64
          }
        }
        continue;
      }
      // Non-table-0 or non-scalar: copy verbatim
      for (let i = instrStart; i < r.p; i++) out.push(rawBody[i]);
    } else {
      skipInstrOperands(op, r);
      for (let i = instrStart; i < r.p; i++) out.push(rawBody[i]);
    }
  }
  return new Uint8Array(out);
}

export function emulateFpCasts(bytes, options = {}) {
  const skipFloatSigs = options.skipFloatSigs !== false;
  const b = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  if (b.length < 8 || b[0] !== 0x00 || b[1] !== 0x61 || b[2] !== 0x73 || b[3] !== 0x6d) {
    return b;
  }

  // Pass 1: parse top-level sections
  const sections = [];
  const r = new Reader(b, 8, b.length);
  while (r.p < r.end) {
    const id = r.u8();
    const len = r.uleb();
    const start = r.p;
    const end = start + len;
    sections.push({ id, start, end });
    r.p = end;
  }

  const typeSec = sections.find(s => s.id === 1);
  const impSec = sections.find(s => s.id === 2);
  const funcSec = sections.find(s => s.id === 3);
  const expSec = sections.find(s => s.id === 7);
  const elemSec = sections.find(s => s.id === 9);
  const codeSec = sections.find(s => s.id === 10);
  if (!typeSec || !funcSec || !elemSec || !codeSec) return b;
  // If the module exports its function table (e.g. -rdynamic for dlopen), leave table signatures untouched
  // so dynamically loaded .so modules can register and invoke functions with original ABI signatures.
  if (expSec) {
    const er = new Reader(b, expSec.start, expSec.end);
    const ecnt = er.uleb();
    for (let i = 0; i < ecnt; i++) {
      const nl = er.uleb(); er.p += nl;
      const kind = er.u8();
      er.skipLeb();
      if (kind === 0x01) return b;
    }
  }

  // Parse Type section
  const types = [];
  {
    const tr = new Reader(b, typeSec.start, typeSec.end);
    const cnt = tr.uleb();
    for (let i = 0; i < cnt; i++) {
      const form = tr.u8();
      if (form !== 0x60) return b; // GC / unsupported type form
      const np = tr.uleb();
      const params = [];
      for (let j = 0; j < np; j++) params.push(tr.u8());
      const nr = tr.uleb();
      const results = [];
      for (let j = 0; j < nr; j++) results.push(tr.u8());
      types.push({ params, results });
    }
  }

  // Count imported functions and record their type indices
  const funcTypeIdx = [];
  if (impSec) {
    const ir = new Reader(b, impSec.start, impSec.end);
    const cnt = ir.uleb();
    for (let i = 0; i < cnt; i++) {
      const ml = ir.uleb(); ir.p += ml;
      const nl = ir.uleb(); ir.p += nl;
      const kind = ir.u8();
      if (kind === 0x00) { // func
        funcTypeIdx.push(ir.uleb());
      } else if (kind === 0x01) { // imported table (PIC / dylink): leave table signatures untouched
        return b;
      } else if (kind === 0x02) { // memory
        const lim = ir.u8(); ir.skipLeb(); if (lim & 1) ir.skipLeb();
      } else if (kind === 0x03) { // global
        ir.u8(); ir.u8();
      } else if (kind === 0x04) { // tag
        ir.u8(); ir.skipLeb();
      } else {
        return b;
      }
    }
  }
  const numImportedFuncs = funcTypeIdx.length;

  // Parse Function section
  const definedTypeIdx = [];
  {
    const fr = new Reader(b, funcSec.start, funcSec.end);
    const cnt = fr.uleb();
    for (let i = 0; i < cnt; i++) {
      const ti = fr.uleb();
      definedTypeIdx.push(ti);
      funcTypeIdx.push(ti);
    }
  }
  const totalOrigFuncs = funcTypeIdx.length;

  // Parse Element section (only transform active table-0 flags=0 segments)
  const elemSegs = [];
  const uniqueElemFuncs = new Map(); // origFuncIdx -> thunkFuncIdx
  let maxArity = 0;
  {
    const er = new Reader(b, elemSec.start, elemSec.end);
    const cnt = er.uleb();
    for (let i = 0; i < cnt; i++) {
      const segStart = er.p;
      const flags = er.uleb();
      if (flags === 0) {
        const exprStart = er.p;
        while (er.p < er.end) {
          const op = er.u8();
          if (op === 0x0b) break;
          skipInstrOperands(op, er);
        }
        const exprEnd = er.p;
        const n = er.uleb();
        const funcs = [];
        for (let j = 0; j < n; j++) {
          const fidx = er.uleb();
          funcs.push(fidx);
          const sig = types[funcTypeIdx[fidx]];
          if (isEligibleSig(sig, skipFloatSigs)) {
            if (!uniqueElemFuncs.has(fidx)) {
              uniqueElemFuncs.set(fidx, -1);
            }
            if (sig.params.length > maxArity) maxArity = sig.params.length;
          }
        }
        elemSegs.push({ flags: 0, exprBytes: b.subarray(exprStart, exprEnd), funcs });
      } else {
        // Unsupported/passive elem segment: bail safely
        return b;
      }
    }
  }
  if (uniqueElemFuncs.size === 0) return b;

  // Ensure maxArity also covers all eligible call_indirect types in the module
  for (const sig of types) {
    if (isEligibleSig(sig, skipFloatSigs)) {
      if (sig.params.length > maxArity) maxArity = sig.params.length;
    }
  }

  // Assign new thunk function indices & new uniform type index
  const fpTypeIdx = types.length;
  let nextFuncIdx = totalOrigFuncs;
  const thunkList = [];
  for (const fidx of uniqueElemFuncs.keys()) {
    const thunkIdx = nextFuncIdx++;
    uniqueElemFuncs.set(fidx, thunkIdx);
    thunkList.push({ origFuncIdx: fidx, sig: types[funcTypeIdx[fidx]] });
  }

  // Build new Type section
  const newTypePayload = [];
  pushUleb(newTypePayload, types.length + 1);
  // Copy existing type entries verbatim
  {
    const tr = new Reader(b, typeSec.start, typeSec.end);
    tr.uleb(); // skip old count
    for (let i = tr.p; i < typeSec.end; i++) newTypePayload.push(b[i]);
  }
  newTypePayload.push(0x60);
  pushUleb(newTypePayload, maxArity);
  for (let i = 0; i < maxArity; i++) newTypePayload.push(TYPE_I64);
  newTypePayload.push(1, TYPE_I64);

  // Build new Function section
  const newFuncPayload = [];
  pushUleb(newFuncPayload, definedTypeIdx.length + thunkList.length);
  for (const ti of definedTypeIdx) pushUleb(newFuncPayload, ti);
  for (let i = 0; i < thunkList.length; i++) pushUleb(newFuncPayload, fpTypeIdx);

  // Build new Element section
  const newElemPayload = [];
  pushUleb(newElemPayload, elemSegs.length);
  for (const seg of elemSegs) {
    newElemPayload.push(0x00); // flags = 0
    for (let i = 0; i < seg.exprBytes.length; i++) newElemPayload.push(seg.exprBytes[i]);
    pushUleb(newElemPayload, seg.funcs.length);
    for (const fidx of seg.funcs) {
      const mapped = uniqueElemFuncs.get(fidx);
      pushUleb(newElemPayload, mapped !== undefined ? mapped : fidx);
    }
  }

  // Build new Code section: rewrite functions containing call_indirect, append thunks
  const codeChunks = [];
  let totalCodePayloadLen = 0;
  const countHdr = [];
  pushUleb(countHdr, definedTypeIdx.length + thunkList.length);
  codeChunks.push(new Uint8Array(countHdr));
  totalCodePayloadLen += countHdr.length;

  {
    const cr = new Reader(b, codeSec.start, codeSec.end);
    const cnt = cr.uleb();
    for (let i = 0; i < cnt; i++) {
      const bodyLen = cr.uleb();
      const bodyStart = cr.p;
      const bodyEnd = bodyStart + bodyLen;
      const rawBody = b.subarray(bodyStart, bodyEnd);
      cr.p = bodyEnd;
      const numParams = types[definedTypeIdx[i]].params.length;
      const rewritten = rewriteFuncBody(rawBody, types, fpTypeIdx, maxArity, numParams, skipFloatSigs);
      const finalBody = rewritten || rawBody;
      const lenBuf = [];
      pushUleb(lenBuf, finalBody.length);
      codeChunks.push(new Uint8Array(lenBuf));
      codeChunks.push(finalBody);
      totalCodePayloadLen += lenBuf.length + finalBody.length;
    }
  }
  for (const th of thunkList) {
    const tbody = buildThunkBody(th.origFuncIdx, th.sig, maxArity);
    const lenBuf = [];
    pushUleb(lenBuf, tbody.length);
    codeChunks.push(new Uint8Array(lenBuf));
    codeChunks.push(new Uint8Array(tbody));
    totalCodePayloadLen += lenBuf.length + tbody.length;
  }

  // Reassemble final wasm binary
  const outParts = [b.subarray(0, 8)];
  function emitSec(id, payloadBytes) {
    const hdr = [id];
    pushUleb(hdr, payloadBytes.length);
    outParts.push(new Uint8Array(hdr), payloadBytes);
  }
  for (const s of sections) {
    if (s.id === 1) {
      emitSec(1, new Uint8Array(newTypePayload));
    } else if (s.id === 3) {
      emitSec(3, new Uint8Array(newFuncPayload));
    } else if (s.id === 4) {
      // Uncap funcref table 0 max so runtime dlsym trampolines can grow the real table.
      const tr = new Reader(b, s.start, s.end);
      const cnt = tr.uleb();
      const tb = [];
      pushUleb(tb, cnt);
      for (let ti = 0; ti < cnt; ti++) {
        const et = tr.u8();
        const flags = tr.u8();
        const min = tr.uleb();
        if (flags & 1) tr.uleb();
        tb.push(et, flags & ~1);
        pushUleb(tb, min);
      }
      emitSec(4, new Uint8Array(tb));
    } else if (s.id === 7) {
      // Append export "__vmia_fp_table" -> table 0 so vmia.mjs can install fpCast-compatible trampolines.
      const er = new Reader(b, s.start, s.end);
      const cnt = er.uleb();
      const bodyRest = b.subarray(er.p, s.end);
      const expName = [95,95,118,109,105,97,95,102,112,95,116,97,98,108,101]; // "__vmia_fp_table"
      const ep = [];
      pushUleb(ep, cnt + 1);
      const out = new Uint8Array(ep.length + bodyRest.length + 1 + expName.length + 2);
      out.set(ep, 0);
      out.set(bodyRest, ep.length);
      let k = ep.length + bodyRest.length;
      out[k++] = expName.length;
      out.set(expName, k); k += expName.length;
      out[k++] = 0x01; // table
      out[k++] = 0x00; // table index 0
      emitSec(7, out);
    } else if (s.id === 9) {
      emitSec(9, new Uint8Array(newElemPayload));
    } else if (s.id === 10) {
      const hdr = [10];
      pushUleb(hdr, totalCodePayloadLen);
      outParts.push(new Uint8Array(hdr));
      for (const ch of codeChunks) outParts.push(ch);
    } else if (s.id === 0) {
      // Skip custom sections (e.g. name) whose indices would shift after appending thunks
      continue;
    } else {
      const hdr = [s.id];
      pushUleb(hdr, s.end - s.start);
      outParts.push(new Uint8Array(hdr), b.subarray(s.start, s.end));
    }
  }

  let totalLen = 0;
  for (const p of outParts) totalLen += p.length;
  const result = new Uint8Array(totalLen);
  let off = 0;
  for (const p of outParts) {
    result.set(p, off);
    off += p.length;
  }
  return result;
}
