// Browser WebGPU backend for VMIA's Vulkan Compute forwarding (HOST_GPU_CAPSET_VULKAN = 26).
// Shares the same GPUDevice as WebGPUGl / screen.mjs when available, implementing HostVkApi
// buffer, SPIR-V compute shader -> WGSL translation, pipeline, and dispatch primitives directly
// on WebGPU.

const SPIRV_MAGIC = 0x07230203;
const UTF8_DECODER = new TextDecoder();
const UTF8_ENCODER = new TextEncoder();

function decodeSpvString(words, start, end) {
  const bytes = [];
  for (let i = start; i < end; i++) {
    const w = words[i];
    for (let s = 0; s < 32; s += 8) {
      const b = (w >>> s) & 0xff;
      if (b === 0) return UTF8_DECODER.decode(new Uint8Array(bytes));
      bytes.push(b);
    }
  }
  return UTF8_DECODER.decode(new Uint8Array(bytes));
}

function spvStringWordCount(words, start, end) {
  for (let i = start; i < end; i++) {
    const w = words[i];
    if ((w & 0xff) === 0 || ((w >>> 8) & 0xff) === 0 || ((w >>> 16) & 0xff) === 0 || ((w >>> 24) & 0xff) === 0) {
      return i - start + 1;
    }
  }
  return end - start;
}

// Lightweight SPIR-V 1.0-1.5 Compute -> WGSL translator for storage-buffer compute shaders.
// If the input does not start with SPIRV_MAGIC, treats it as UTF-8 WGSL source directly.
export function spirvToWgsl(bytes) {
  if (bytes.byteLength < 20) return UTF8_DECODER.decode(bytes);
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  if (view.getUint32(0, true) !== SPIRV_MAGIC) {
    return UTF8_DECODER.decode(bytes).replace(/\0+$/, '');
  }
  const nwords = bytes.byteLength >>> 2;
  const words = new Uint32Array(nwords);
  for (let i = 0; i < nwords; i++) words[i] = view.getUint32(i * 4, true);

  let entryFunc = 0;
  let entryName = 'main';
  const localSize = [1, 1, 1];
  const dec = new Map();       // id -> { set, binding, builtin, block, bufferBlock }
  const memberDec = new Map(); // `${id}:${member}` -> { offset, builtin }
  const types = new Map();     // id -> type descriptor
  const consts = new Map();    // id -> { type, val, expr }
  const vars = new Map();      // id -> { ptrType, storageClass, name }
  const names = new Map();
  let glslExtId = 0;

  const getDec = id => {
    let d = dec.get(id);
    if (!d) { d = {}; dec.set(id, d); }
    return d;
  };

  // Pass 1: declarations, types, constants, decorations, global variables.
  const bodyOps = [];
  let inFunc = 0;
  for (let pc = 5; pc < nwords;) {
    const head = words[pc];
    const op = head & 0xffff;
    const wc = head >>> 16;
    if (wc === 0 || pc + wc > nwords) break;
    const end = pc + wc;

    if (op === 11) { // OpExtInstImport
      const id = words[pc + 1];
      const name = decodeSpvString(words, pc + 2, end);
      if (name === 'GLSL.std.450') glslExtId = id;
    } else if (op === 5) { // OpName
      names.set(words[pc + 1], decodeSpvString(words, pc + 2, end));
    } else if (op === 15) { // OpEntryPoint
      if (words[pc + 1] === 5) { // GLCompute
        entryFunc = words[pc + 2];
        entryName = decodeSpvString(words, pc + 3, end) || 'main';
      }
    } else if (op === 16) { // OpExecutionMode
      if (words[pc + 2] === 17 && wc >= 6) { // LocalSize
        localSize[0] = words[pc + 3];
        localSize[1] = words[pc + 4];
        localSize[2] = words[pc + 5];
      }
    } else if (op === 71) { // OpDecorate
      const id = words[pc + 1], d = words[pc + 2];
      const info = getDec(id);
      if (d === 34) info.set = words[pc + 3];
      else if (d === 33) info.binding = words[pc + 3];
      else if (d === 11) info.builtin = words[pc + 3];
      else if (d === 2) info.block = true;
      else if (d === 3) info.bufferBlock = true;
    } else if (op === 72) { // OpMemberDecorate
      const key = `${words[pc + 1]}:${words[pc + 2]}`;
      const m = memberDec.get(key) || {};
      if (words[pc + 3] === 35) m.offset = words[pc + 4];
      else if (words[pc + 3] === 11) m.builtin = words[pc + 4];
      memberDec.set(key, m);
    } else if (op === 19) types.set(words[pc + 1], {kind: 'void'});
    else if (op === 20) types.set(words[pc + 1], {kind: 'bool'});
    else if (op === 21) types.set(words[pc + 1], {kind: 'int', width: words[pc + 2], signed: words[pc + 3] !== 0});
    else if (op === 22) types.set(words[pc + 1], {kind: 'float', width: words[pc + 2]});
    else if (op === 23) types.set(words[pc + 1], {kind: 'vec', elem: words[pc + 2], count: words[pc + 3]});
    else if (op === 28) types.set(words[pc + 1], {kind: 'array', elem: words[pc + 2], lenId: words[pc + 3]});
    else if (op === 29) types.set(words[pc + 1], {kind: 'rarray', elem: words[pc + 2]});
    else if (op === 30) {
      const members = [];
      for (let i = pc + 2; i < end; i++) members.push(words[i]);
      types.set(words[pc + 1], {kind: 'struct', members});
    } else if (op === 32) {
      types.set(words[pc + 1], {kind: 'ptr', storage: words[pc + 2], pointee: words[pc + 3]});
    } else if (op === 41) { // OpConstantTrue
      consts.set(words[pc + 2], {type: words[pc + 1], val: true, expr: 'true'});
    } else if (op === 42) { // OpConstantFalse
      consts.set(words[pc + 2], {type: words[pc + 1], val: false, expr: 'false'});
    } else if (op === 43 || op === 50) { // OpConstant / OpSpecConstant
      const tid = words[pc + 1], id = words[pc + 2];
      const t = types.get(tid);
      if (t?.kind === 'float') {
        const dv = new DataView(new ArrayBuffer(4));
        dv.setUint32(0, words[pc + 3], true);
        const f = dv.getFloat32(0, true);
        const s = Number.isInteger(f) ? `${f}.0` : `${f}`;
        consts.set(id, {type: tid, val: f, expr: `f32(${s})`});
      } else if (t?.kind === 'int' && t.signed) {
        const iv = words[pc + 3] | 0;
        consts.set(id, {type: tid, val: iv, expr: `i32(${iv})`});
      } else {
        const uv = words[pc + 3] >>> 0;
        consts.set(id, {type: tid, val: uv, expr: `u32(${uv})`});
      }
    } else if (op === 54) { // OpFunction
      inFunc = words[pc + 2];
    } else if (op === 56) { // OpFunctionEnd
      inFunc = 0;
    } else if (op === 59 && !inFunc) { // Module-scope OpVariable
      const ptrType = words[pc + 1], id = words[pc + 2], storage = words[pc + 3];
      vars.set(id, {ptrType, storage, name: `v${id}`});
    } else if (inFunc === entryFunc && entryFunc !== 0) {
      bodyOps.push({op, args: words.slice(pc + 1, end)});
    }
    pc = end;
  }

  const wgslType = tid => {
    const t = types.get(tid);
    if (!t) return 'u32';
    switch (t.kind) {
    case 'bool': return 'bool';
    case 'int': return t.signed ? 'i32' : 'u32';
    case 'float': return 'f32';
    case 'vec': return `vec${t.count}<${wgslType(t.elem)}>`;
    case 'rarray': return `array<${wgslType(t.elem)}>`;
    case 'array': {
      const c = consts.get(t.lenId);
      return `array<${wgslType(t.elem)}, ${c ? c.val : 1}>`;
    }
    case 'struct': return `S${tid}`;
    case 'ptr': return wgslType(t.pointee);
    default: return 'u32';
    }
  };

  const out = [];
  // Emit structs referenced by storage/uniform buffers.
  for (const [tid, t] of types) {
    if (t.kind !== 'struct') continue;
    const fields = t.members.map((m, idx) => `  m${idx}: ${wgslType(m)},`).join('\n');
    out.push(`struct S${tid} {\n${fields}\n}`);
  }

  // Emit storage/uniform/workgroup variables and collect built-in params.
  const builtinParams = [];
  const builtinNames = new Map();
  const BUILTIN_MAP = {
    24: ['num_workgroups', 'vec3<u32>'],
    26: ['workgroup_id', 'vec3<u32>'],
    27: ['local_invocation_id', 'vec3<u32>'],
    28: ['global_invocation_id', 'vec3<u32>'],
    29: ['local_invocation_index', 'u32'],
  };

  for (const [id, v] of vars) {
    const d = dec.get(id) || {};
    const pt = types.get(v.ptrType);
    const pointee = pt ? pt.pointee : 0;
    if (d.builtin !== undefined && BUILTIN_MAP[d.builtin]) {
      const [bname, btype] = BUILTIN_MAP[d.builtin];
      builtinParams.push(`@builtin(${bname}) b_${id}: ${btype}`);
      builtinNames.set(id, `b_${id}`);
    } else if (d.binding !== undefined) {
      const set = d.set ?? 0;
      const isUniform = v.storage === 2 && !dec.get(pointee)?.bufferBlock;
      const qual = isUniform ? 'var<uniform>' : 'var<storage, read_write>';
      out.push(`@group(${set}) @binding(${d.binding}) ${qual} ${v.name}: ${wgslType(pointee)};`);
    } else if (v.storage === 4) { // Workgroup
      out.push(`var<workgroup> ${v.name}: ${wgslType(pointee)};`);
    }
  }

  // Translate entry function SSA values.
  const exprs = new Map();
  const ptrExprs = new Map();
  for (const [id, c] of consts) exprs.set(id, c.expr);
  for (const [id, v] of vars) {
    ptrExprs.set(id, builtinNames.get(id) || v.name);
    if (builtinNames.has(id)) exprs.set(id, builtinNames.get(id));
  }

  const lines = [];
  const val = id => exprs.get(id) ?? `t${id}`;

  const BINOPS = {
    128: '+', 129: '+', 130: '-', 131: '-', 132: '*', 133: '*', 134: '/', 135: '/', 136: '/',
    137: '%', 138: '%', 194: '>>', 195: '>>', 196: '<<', 197: '|', 198: '^', 199: '&',
    170: '==', 171: '!=', 172: '>', 173: '>', 174: '>=', 175: '>=', 176: '<', 177: '<',
    178: '<=', 179: '<=', 180: '==', 182: '!=', 184: '<', 186: '>', 188: '<=', 190: '>=',
    167: '&&', 166: '||',
  };
  const GLSL_FN = {
    4: 'abs', 27: 'exp', 28: 'log', 26: 'pow', 31: 'sqrt', 37: 'min', 40: 'max', 43: 'clamp',
    13: 'sin', 14: 'cos', 21: 'tanh', 50: 'fma',
  };

  for (const {op, args} of bodyOps) {
    if (op === 59) { // Function-local OpVariable
      const pt = types.get(args[0]);
      lines.push(`  var v${args[1]}: ${wgslType(pt ? pt.pointee : 0)};`);
      ptrExprs.set(args[1], `v${args[1]}`);
    } else if (op === 65 || op === 66) { // OpAccessChain / OpInBoundsAccessChain
      const id = args[1], base = args[2];
      let cur = ptrExprs.get(base) || `v${base}`;
      let curType = types.get(vars.get(base)?.ptrType)?.pointee ?? 0;
      for (let i = 3; i < args.length; i++) {
        const idxId = args[i];
        const ct = types.get(curType);
        if (ct?.kind === 'struct') {
          const mIdx = consts.get(idxId)?.val ?? 0;
          cur = `${cur}.m${mIdx}`;
          curType = ct.members[mIdx];
        } else if (ct?.kind === 'vec') {
          const mIdx = consts.get(idxId)?.val ?? 0;
          cur = `${cur}[${mIdx}]`;
          curType = ct.elem;
        } else {
          cur = `${cur}[${val(idxId)}]`;
          if (ct?.elem) curType = ct.elem;
        }
      }
      ptrExprs.set(id, cur);
    } else if (op === 61) { // OpLoad
      const id = args[1], ptr = args[2];
      const p = ptrExprs.get(ptr) || val(ptr);
      lines.push(`  let t${id} = ${p};`);
      exprs.set(id, `t${id}`);
    } else if (op === 62) { // OpStore
      const ptr = args[0], obj = args[1];
      const p = ptrExprs.get(ptr) || `v${ptr}`;
      lines.push(`  ${p} = ${val(obj)};`);
    } else if (op === 81) { // OpCompositeExtract
      const id = args[1], comp = args[2], idx = args[3];
      lines.push(`  let t${id} = ${val(comp)}[${idx}];`);
      exprs.set(id, `t${id}`);
    } else if (op === 80) { // OpCompositeConstruct
      const tid = args[0], id = args[1];
      const elems = [];
      for (let i = 2; i < args.length; i++) elems.push(val(args[i]));
      lines.push(`  let t${id} = ${wgslType(tid)}(${elems.join(', ')});`);
      exprs.set(id, `t${id}`);
    } else if (op === 126 || op === 127) { // OpSNegate / OpFNegate
      lines.push(`  let t${args[1]} = -(${val(args[2])});`);
      exprs.set(args[1], `t${args[1]}`);
    } else if (op === 168) { // OpLogicalNot
      lines.push(`  let t${args[1]} = !(${val(args[2])});`);
      exprs.set(args[1], `t${args[1]}`);
    } else if (op === 169) { // OpSelect
      lines.push(`  let t${args[1]} = select(${val(args[4])}, ${val(args[3])}, ${val(args[2])});`);
      exprs.set(args[1], `t${args[1]}`);
    } else if (op === 109 || op === 110 || op === 111 || op === 112) { // Numeric casts
      lines.push(`  let t${args[1]} = ${wgslType(args[0])}(${val(args[2])});`);
      exprs.set(args[1], `t${args[1]}`);
    } else if (op === 124) { // OpBitcast
      lines.push(`  let t${args[1]} = bitcast<${wgslType(args[0])}>(${val(args[2])});`);
      exprs.set(args[1], `t${args[1]}`);
    } else if (op === 12 && args[2] === glslExtId) { // OpExtInst GLSL.std.450
      const fn = GLSL_FN[args[3]];
      if (fn) {
        const fargs = [];
        for (let i = 4; i < args.length; i++) fargs.push(val(args[i]));
        lines.push(`  let t${args[1]} = ${fn}(${fargs.join(', ')});`);
        exprs.set(args[1], `t${args[1]}`);
      }
    } else if (BINOPS[op]) {
      lines.push(`  let t${args[1]} = (${val(args[2])} ${BINOPS[op]} ${val(args[3])});`);
      exprs.set(args[1], `t${args[1]}`);
    } else if (op === 253) { // OpReturn
      lines.push('  return;');
    }
  }

  out.push(`@compute @workgroup_size(${localSize[0]}, ${localSize[1]}, ${localSize[2]})`);
  out.push(`fn ${entryName}(${builtinParams.join(', ')}) {`);
  out.push(lines.join('\n'));
  out.push('}');
  return out.join('\n');
}

function vkFormatToWebGPU(vkFmt) {
  switch (vkFmt) {
  case 9: return 'r8unorm';              // VK_FORMAT_R8_UNORM
  case 10: return 'r8snorm';             // VK_FORMAT_R8_SNORM
  case 13: return 'r8uint';              // VK_FORMAT_R8_UINT
  case 14: return 'r8sint';              // VK_FORMAT_R8_SINT
  case 16: return 'rg8unorm';            // VK_FORMAT_R8G8_UNORM
  case 17: return 'rg8snorm';            // VK_FORMAT_R8G8_SNORM
  case 20: return 'rg8uint';             // VK_FORMAT_R8G8_UINT
  case 21: return 'rg8sint';             // VK_FORMAT_R8G8_SINT
  case 37: return 'rgba8unorm';          // VK_FORMAT_R8G8B8A8_UNORM
  case 38: return 'rgba8snorm';          // VK_FORMAT_R8G8B8A8_SNORM
  case 41: return 'rgba8uint';           // VK_FORMAT_R8G8B8A8_UINT
  case 42: return 'rgba8sint';           // VK_FORMAT_R8G8B8A8_SINT
  case 43: return 'rgba8unorm-srgb';     // VK_FORMAT_R8G8B8A8_SRGB
  case 44: return 'bgra8unorm';          // VK_FORMAT_B8G8R8A8_UNORM
  case 50: return 'bgra8unorm-srgb';     // VK_FORMAT_B8G8R8A8_SRGB
  case 51: return 'rgba8unorm';          // VK_FORMAT_A8B8G8R8_UNORM_PACK32
  case 57: return 'rgba8unorm-srgb';     // VK_FORMAT_A8B8G8R8_SRGB_PACK32
  case 64: return 'rgb10a2unorm';        // VK_FORMAT_A2B10G10R10_UNORM_PACK32
  case 68: return 'rgb10a2uint';         // VK_FORMAT_A2B10G10R10_UINT_PACK32
  case 74: return 'r16uint';             // VK_FORMAT_R16_UINT
  case 75: return 'r16sint';             // VK_FORMAT_R16_SINT
  case 76: return 'r16float';            // VK_FORMAT_R16_SFLOAT
  case 81: return 'rg16uint';            // VK_FORMAT_R16G16_UINT
  case 82: return 'rg16sint';            // VK_FORMAT_R16G16_SINT
  case 83: return 'rg16float';           // VK_FORMAT_R16G16_SFLOAT
  case 95: return 'rgba16uint';          // VK_FORMAT_R16G16B16A16_UINT
  case 96: return 'rgba16sint';          // VK_FORMAT_R16G16B16A16_SINT
  case 97: return 'rgba16float';         // VK_FORMAT_R16G16B16A16_SFLOAT
  case 98: return 'r32uint';             // VK_FORMAT_R32_UINT
  case 99: return 'r32sint';             // VK_FORMAT_R32_SINT
  case 100: return 'r32float';           // VK_FORMAT_R32_SFLOAT
  case 101: return 'rg32uint';           // VK_FORMAT_R32G32_UINT
  case 102: return 'rg32sint';           // VK_FORMAT_R32G32_SINT
  case 103: return 'rg32float';          // VK_FORMAT_R32G32_SFLOAT
  case 107: return 'rgba32uint';         // VK_FORMAT_R32G32B32A32_UINT
  case 108: return 'rgba32sint';         // VK_FORMAT_R32G32B32A32_SINT
  case 109: return 'rgba32float';        // VK_FORMAT_R32G32B32A32_SFLOAT
  case 122: return 'rg11b10ufloat';      // VK_FORMAT_B10G11R11_UFLOAT_PACK32
  case 123: return 'rgb9e5ufloat';       // VK_FORMAT_E5B9G9R9_UFLOAT_PACK32
  case 124: return 'depth16unorm';       // VK_FORMAT_D16_UNORM
  case 125: return 'depth24plus';        // VK_FORMAT_X8_D24_UNORM_PACK32
  case 126: return 'depth32float';       // VK_FORMAT_D32_SFLOAT
  case 127: return 'depth24plus-stencil8'; // VK_FORMAT_S8_UINT (backed by depth24plus-stencil8 so frag_depth shaders validate cleanly)
  case 128: return 'depth24plus-stencil8'; // VK_FORMAT_D16_UNORM_S8_UINT (WebGPU has no depth16unorm-stencil8)
  case 129: return 'depth24plus-stencil8'; // VK_FORMAT_D24_UNORM_S8_UINT
  case 130: return 'depth32float-stencil8'; // VK_FORMAT_D32_SFLOAT_S8_UINT
  case 131: case 133: return 'bc1-rgba-unorm';       // VK_FORMAT_BC1_RGB/RGBA_UNORM_BLOCK
  case 132: case 134: return 'bc1-rgba-unorm-srgb';  // VK_FORMAT_BC1_RGB/RGBA_SRGB_BLOCK
  case 135: return 'bc2-rgba-unorm';                 // VK_FORMAT_BC2_UNORM_BLOCK
  case 136: return 'bc2-rgba-unorm-srgb';            // VK_FORMAT_BC2_SRGB_BLOCK
  case 137: return 'bc3-rgba-unorm';                 // VK_FORMAT_BC3_UNORM_BLOCK
  case 138: return 'bc3-rgba-unorm-srgb';            // VK_FORMAT_BC3_SRGB_BLOCK
  case 139: return 'bc4-r-unorm';                    // VK_FORMAT_BC4_UNORM_BLOCK
  case 140: return 'bc4-r-snorm';                    // VK_FORMAT_BC4_SNORM_BLOCK
  case 141: return 'bc5-rg-unorm';                   // VK_FORMAT_BC5_UNORM_BLOCK
  case 142: return 'bc5-rg-snorm';                   // VK_FORMAT_BC5_SNORM_BLOCK
  case 143: return 'bc6h-rgb-ufloat';                // VK_FORMAT_BC6H_UFLOAT_BLOCK
  case 144: return 'bc6h-rgb-float';                 // VK_FORMAT_BC6H_SFLOAT_BLOCK
  case 145: return 'bc7-rgba-unorm';                 // VK_FORMAT_BC7_UNORM_BLOCK
  case 146: return 'bc7-rgba-unorm-srgb';            // VK_FORMAT_BC7_SRGB_BLOCK
  default: return 'rgba8unorm';
  }
}

function webgpuFormatBytesPerPixel(fmt) {
  switch (fmt) {
  case 'rgba32float': case 'rgba32uint': case 'rgba32sint': return 16;
  case 'rgba16float': case 'rgba16uint': case 'rgba16sint': case 'rg32float': case 'rg32uint': case 'rg32sint': return 8;
  case 'r8unorm': case 'r8snorm': case 'r8uint': case 'r8sint': return 1;
  case 'rg8unorm': case 'rg8snorm': case 'rg8uint': case 'rg8sint': case 'r16float': case 'r16uint': case 'r16sint': case 'depth16unorm': return 2;
  default: return 4;
  }
}

function vkTopologyToWebGPU(topo) {
  switch (topo) {
  case 0: return 'point-list';
  case 1: return 'line-list';
  case 2: return 'line-strip';
  case 3: return 'triangle-list';
  case 4: return 'triangle-strip';
  default: return 'triangle-list';
  }
}

function vkBlendFactorToWebGPU(f) {
  switch (f) {
  case 0: return 'zero';
  case 1: return 'one';
  case 2: return 'src';
  case 3: return 'one-minus-src';
  case 4: return 'dst';
  case 5: return 'one-minus-dst';
  case 6: return 'src-alpha';
  case 7: return 'one-minus-src-alpha';
  case 8: return 'dst-alpha';
  case 9: return 'one-minus-dst-alpha';
  case 10: return 'constant';
  case 11: return 'one-minus-constant';
  case 12: return 'constant';
  case 13: return 'one-minus-constant';
  case 14: return 'src-alpha-saturated';
  default: return 'one';
  }
}

function vkBlendOpToWebGPU(op) {
  switch (op) {
  case 0: return 'add';
  case 1: return 'subtract';
  case 2: return 'reverse-subtract';
  case 3: return 'min';
  case 4: return 'max';
  default: return 'add';
  }
}

function vkCompareOpToWebGPU(op) {
  switch (op) {
  case 0: return 'never';
  case 1: return 'less';
  case 2: return 'equal';
  case 3: return 'less-equal';
  case 4: return 'greater';
  case 5: return 'not-equal';
  case 6: return 'greater-equal';
  case 7: return 'always';
  default: return 'less-equal';
  }
}

function vkStencilOpToWebGPU(op) {
  switch (op) {
  case 0: return 'keep';
  case 1: return 'zero';
  case 2: return 'replace';
  case 3: return 'increment-clamp';
  case 4: return 'decrement-clamp';
  case 5: return 'invert';
  case 6: return 'increment-wrap';
  case 7: return 'decrement-wrap';
  default: return 'keep';
  }
}

function fnv1aHex(bytes) {
  let h = 0x811c9dc5;
  for (let i = 0; i < bytes.byteLength; ++i) {
    h ^= bytes[i];
    h = Math.imul(h, 0x01000193);
  }
  return `${bytes.byteLength}:${(h >>> 0).toString(16)}`;
}

export class WebGPUVk {
  #device;
  #adapterInfo;
  #compiler = null;       // glsl2wgsl.wasm (with naga spv-in -> wgsl-out)
  #wgslCache = new Map(); // fnv1aHex(spirv) -> { wgsl, entry_points, bindings }
  #buffers = new Map();   // id -> { gpu: GPUBuffer, size: number, shadow: Uint8Array }
  #images = new Map();    // id -> { texture: GPUTexture, view: GPUTextureView, width, height, format }
  #samplers = new Map();  // id -> GPUSampler
  #shaders = new Map();   // id -> { module: GPUShaderModule, wgsl: string, entryPoints, bindings }
  #pipelines = new Map(); // id -> { pipeline: GPUComputePipeline | GPURenderPipeline, kind }
  #exported = new Map();  // virtio-gpu resId -> imgId
  #activeEnc = null;
  #encGen = 1;
  #pendingBlitFlush = false;
  #activePass = null;
  #activeDepthImg = null;
  #activeRpLoadDesc = null;
  #activeColorFormats = [];
  #activeColorRefs = [];
  #activeDepthRef = null;
  #noAttDummyImg = null;
  #activeColorImgIds = new Set();
  #inputAttachmentCopies = null;
  #tboUnpackPipe = null;
  #dummyFsMod = null;
  #activeDepthFormat = null;
  #activeSampleCount = 1;
  #occlusionQuerySet = null;
  #queryResolveBuf = null;
  #queryAvailOneBuf = null;
  #queryAvailZeroBuf = null;
  #occQueryActive = false;
  #pendingOccQuerySlot = -1;
  #usedOccQueries = new Set();
  #clearAttPipelines = new Map();
  #clearAttUbo = null;
  #clearAttUboOff = 0;
  #drawParamsBufId = null;
  #drawParamsSlot = 0;
  #pendingFsStorageReads = new Map();
  #pendingReinterpWritebacks = [];
  #dummyStorageTex = new Map();
  #wake = null;
  #depthCopyPipe = null;
  #depthUploadPipes = new Map();
  #depthReadbackPipe = null;
  #activePassWidth = 0;
  #activePassHeight = 0;
  #pendingViewport = null;
  #viewportYFlip = true;
  #viewportNegH = false;
  #viewportZFlip = false;
  #viewportClipAdj = null;
  #pendingScissor = null;
  #pendingStencilRef = null;
  #pendingStencilRefFront = 0;
  #pendingStencilRefBack = 0;
  #pendingBlendConst = null;
  #dynamicDepthBias = null;
  #ptVpBuf = null;
  #ptVpSlot = 0;
  #pendingReads = 0;
  #lastRenderedImgId = 0;
  #bindGroupCache = new Map(); // cacheKey -> GPUBindGroup
  #pipeGen = 0;                // unique generation per GPURenderPipeline/GPUComputePipeline
  #blitPipelines = new Map();  // format -> GPURenderPipeline
  #readbackStageBuf = null;
  #readbackStageSize = 0;
  #readbackStageBusy = false;
  #unalignedVbGpu = null;
  #unalignedVbSize = 0;
  #unalignedVbPos = 0;
  #blitSamplers = null;        // { nearest, linear }
  #blitUbo = null;
  #fanIb = null;
  #fanIbMaxVerts = 0;             // 16B GPUBuffer for UV rect
  #wireIb = null;
  #wireIbMaxVerts = 0;
  #passPipeline = null;
  #passBindGroups = [];           // group index -> last bound GPUBindGroup in active pass
  #bgGroupPool = [];              // reusable per-group scratch buckets for #bindGraphicsResources
  #bgActiveGroups = [];

  constructor(device, adapterInfo = null) {
    this.#device = device;
    this.#adapterInfo = adapterInfo;
    if (device && typeof device.addEventListener === 'function') {
      device.addEventListener('uncapturederror', e => console.error(`vmia: WebGPUVk error: ${e.error?.message || e.error}`));
    }
  }

  get device() { return this.#device; }
  get lastRenderedTexture() { return this.#images.get(this.#lastRenderedImgId)?.texture || null; }

  async initCompiler(url = new URL('./glsl2wgsl.wasm', import.meta.url)) {
    if (this.#compiler) return true;
    try {
      const resp = await fetch(url);
      if (!resp.ok) return false;
      const bytes = await resp.arrayBuffer();
      const {instance} = await WebAssembly.instantiate(bytes, {});
      if (typeof instance.exports.spv2wgsl_compile === 'function') {
        this.#compiler = instance.exports;
        return true;
      }
      return false;
    } catch (err) {
      console.warn('vmia: WebGPUVk failed to load glsl2wgsl.wasm:', err);
      return false;
    }
  }

  setCompiler(exports) {
    if (exports && typeof exports.spv2wgsl_compile === 'function') this.#compiler = exports;
  }

  compileSpirvNaga(spirvBytes) {
    const key = fnv1aHex(spirvBytes);
    const hit = this.#wgslCache.get(key);
    if (hit) return hit;
    if (!this.#compiler) return null;
    const ex = this.#compiler;
    const ptr = ex.glsl2wgsl_alloc(spirvBytes.byteLength);
    new Uint8Array(ex.memory.buffer, ptr, spirvBytes.byteLength).set(spirvBytes);
    const outLen = ex.spv2wgsl_compile(ptr, spirvBytes.byteLength);
    ex.glsl2wgsl_free(ptr, spirvBytes.byteLength);
    const rp = ex.glsl2wgsl_result_ptr();
    const res = JSON.parse(UTF8_DECODER.decode(new Uint8Array(ex.memory.buffer, rp, outLen)));
    if (res.ok && res.wgsl) {
      if (this.#wgslCache.size > 512) this.#wgslCache.clear();
      this.#wgslCache.set(key, res);
    }
    return res;
  }

  exportedTexture(resId) {
    this.flushFrame();
    const imgId = this.#exported.get(resId);
    if (!imgId) return null;
    return this.#images.get(imgId)?.texture || null;
  }

  getExportedTexture(resId) {
    return this.exportedTexture(resId);
  }

  exportImage(imgId, resId) {
    this.#exported.set(resId, imgId);
    return 0;
  }

  static async create() {
    if (typeof navigator === 'undefined' || !navigator.gpu) return null;
    try {
      const adapter = await navigator.gpu.requestAdapter();
      if (!adapter) return null;
      const wantFeatures = [
        'float32-filterable',
        'float32-blendable',
        'indirect-first-instance',
        'depth-clip-control',
        'depth32float-stencil8',
        'rg11b10ufloat-renderable',
        'texture-compression-bc',
        'primitive-index',
        'subgroups',
        'dual-source-blending',
        'bgra8unorm-storage',
      ];
      const requiredFeatures = wantFeatures.filter(f => adapter.features.has(f));
      const requiredLimits = {};
      if (adapter.limits?.maxBufferSize) requiredLimits.maxBufferSize = adapter.limits.maxBufferSize;
      if (adapter.limits?.maxStorageBufferBindingSize) requiredLimits.maxStorageBufferBindingSize = adapter.limits.maxStorageBufferBindingSize;
      if (adapter.limits?.maxColorAttachmentBytesPerSample) requiredLimits.maxColorAttachmentBytesPerSample = adapter.limits.maxColorAttachmentBytesPerSample;
      if (adapter.limits?.maxVertexBuffers) requiredLimits.maxVertexBuffers = adapter.limits.maxVertexBuffers;
      if (adapter.limits?.maxComputeInvocationsPerWorkgroup) requiredLimits.maxComputeInvocationsPerWorkgroup = adapter.limits.maxComputeInvocationsPerWorkgroup;
      if (adapter.limits?.maxComputeWorkgroupSizeX) requiredLimits.maxComputeWorkgroupSizeX = adapter.limits.maxComputeWorkgroupSizeX;
      if (adapter.limits?.maxComputeWorkgroupSizeY) requiredLimits.maxComputeWorkgroupSizeY = adapter.limits.maxComputeWorkgroupSizeY;
      if (adapter.limits?.maxComputeWorkgroupSizeZ) requiredLimits.maxComputeWorkgroupSizeZ = adapter.limits.maxComputeWorkgroupSizeZ;
      if (adapter.limits?.maxComputeWorkgroupStorageSize) requiredLimits.maxComputeWorkgroupStorageSize = adapter.limits.maxComputeWorkgroupStorageSize;
      if (adapter.limits?.maxComputeWorkgroupsPerDimension) requiredLimits.maxComputeWorkgroupsPerDimension = adapter.limits.maxComputeWorkgroupsPerDimension;
      if (adapter.limits?.maxStorageBuffersPerShaderStage) requiredLimits.maxStorageBuffersPerShaderStage = adapter.limits.maxStorageBuffersPerShaderStage;
      if (adapter.limits?.maxStorageTexturesPerShaderStage) requiredLimits.maxStorageTexturesPerShaderStage = adapter.limits.maxStorageTexturesPerShaderStage;
      if (adapter.limits?.maxSampledTexturesPerShaderStage) requiredLimits.maxSampledTexturesPerShaderStage = adapter.limits.maxSampledTexturesPerShaderStage;
      if (adapter.limits?.maxSamplersPerShaderStage) requiredLimits.maxSamplersPerShaderStage = adapter.limits.maxSamplersPerShaderStage;
      if (adapter.limits?.maxUniformBuffersPerShaderStage) requiredLimits.maxUniformBuffersPerShaderStage = adapter.limits.maxUniformBuffersPerShaderStage;
      if (adapter.limits?.maxBindingsPerBindGroup) requiredLimits.maxBindingsPerBindGroup = adapter.limits.maxBindingsPerBindGroup;
      if (adapter.limits?.maxDynamicUniformBuffersPerPipelineLayout) requiredLimits.maxDynamicUniformBuffersPerPipelineLayout = adapter.limits.maxDynamicUniformBuffersPerPipelineLayout;
      if (adapter.limits?.maxDynamicStorageBuffersPerPipelineLayout) requiredLimits.maxDynamicStorageBuffersPerPipelineLayout = adapter.limits.maxDynamicStorageBuffersPerPipelineLayout;
      const device = await adapter.requestDevice({requiredFeatures, requiredLimits});
      if (typeof device.addEventListener === 'function') {
        device.addEventListener('uncapturederror', e => console.error(`vmia: WebGPUVk error: ${e.error?.message || e.error}`));
      }
      return new WebGPUVk(device, adapter.info ?? null);
    } catch {
      return null;
    }
  }

  static fromDevice(device, adapterInfo = null) {
    return device ? new WebGPUVk(device, adapterInfo) : null;
  }

  deviceInfo() {
    const limits = this.#device.limits;
    const desc = typeof this.#adapterInfo === 'string'
      ? this.#adapterInfo
      : (this.#adapterInfo?.description || 'WebGPU');
    return {
      apiVersion: (1 << 22) | (1 << 12), // Vulkan 1.1
      vendorId: 0x1af4,
      deviceId: 0x1050,
      deviceType: 3, // VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU
      maxWorkgroupCount: [
        limits.maxComputeWorkgroupsPerDimension,
        limits.maxComputeWorkgroupsPerDimension,
        limits.maxComputeWorkgroupsPerDimension,
      ],
      maxWorkgroupSize: [
        limits.maxComputeWorkgroupSizeX,
        limits.maxComputeWorkgroupSizeY,
        limits.maxComputeWorkgroupSizeZ,
      ],
      maxWorkgroupInvocations: limits.maxComputeInvocationsPerWorkgroup,
      maxPushConstantSize: 256,
      memoryHeapSize: Math.max(limits.maxBufferSize || 268435456, 512 * 1024 * 1024),
      deviceName: `VMIA WebGPU Vulkan (${desc})`,
    };
  }

  createBuffer(id, size) {
    const aligned = Math.max(16, (Number(size) + 15) & ~15);
    // Add 64 KiB GPU-side slack so suballocated Vulkan UBO/SSBO ranges near buffer tail still
    // satisfy WebGPU's strict minBindingSize against fixed-size shader arrays (up to 64 KiB).
    const maxBuf = this.#device.limits?.maxBufferSize || 268435456;
    const gpuSize = Math.min(aligned + 65536, maxBuf);
    const gpu = this.#device.createBuffer({
      size: gpuSize,
      usage: GPUBufferUsage.STORAGE | GPUBufferUsage.UNIFORM | GPUBufferUsage.VERTEX |
             GPUBufferUsage.INDEX | GPUBufferUsage.INDIRECT | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
    });
    this.#buffers.set(id, {gpu, size: aligned, origSize: Number(size), gpuSize, shadow: new Uint8Array(aligned), boundInBg: false, encGen: 0});
    return 0;
  }

  #evictBindGroups(token) {
    if (this.#bindGroupCache.size === 0) return;
    for (const key of this.#bindGroupCache.keys()) {
      if (key.includes(token)) this.#bindGroupCache.delete(key);
    }
  }

  destroyBuffer(id) {
    const b = this.#buffers.get(id);
    if (b) {
      if (b.boundInBg) {
        this.#evictBindGroups(`:B${id}:`);
        this.#evictBindGroups(`:TBO${id}:`);
      }
      if (b._tboUnpacks) {
        for (const u of b._tboUnpacks.values()) u.gpu.destroy();
        b._tboUnpacks.clear();
      }
      b.gpu.destroy();
      this.#buffers.delete(id);
    }
  }

  writeBuffer(id, offset, bytes) {
    const b = this.#buffers.get(id);
    if (!b) return -22;
    // Preserve command-stream ordering: queue.writeBuffer executes before queue.submit, so
    // flush any open CommandEncoder that already referenced this buffer outside a render pass.
    if (!this.#activePass && this.#activeEnc && b.encGen === this.#encGen) {
      this.flushFrame();
    }
    const off = Number(offset);
    if (off + bytes.byteLength <= b.shadow.byteLength) {
      b.shadow.set(bytes, off);
      b.lastCpuStart = off;
      b.lastCpuEnd = off + bytes.byteLength;
      const aOff = off & ~3;
      const end = Math.min(b.size, (off + bytes.byteLength + 3) & ~3);
      this.#device.queue.writeBuffer(b.gpu, aOff, b.shadow.subarray(aOff, end));
      return 0;
    }
    const alignedLen = (bytes.byteLength + 3) & ~3;
    if (alignedLen === bytes.byteLength && (off & 3) === 0) {
      this.#device.queue.writeBuffer(b.gpu, off, bytes);
    }
    return 0;
  }

  async readBuffer(id, offset, length) {
    const b = this.#buffers.get(id);
    if (!b) return null;
    this.flushFrame();
    const aligned = (length + 3) & ~3;
    const stage = this.#device.createBuffer({
      size: aligned,
      usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
    });
    const enc = this.#device.createCommandEncoder();
    enc.copyBufferToBuffer(b.gpu, Number(offset) & ~3, stage, 0, aligned);
    this.#device.queue.submit([enc.finish()]);
    await stage.mapAsync(GPUMapMode.READ);
    const copy = new Uint8Array(stage.getMappedRange(0, length)).slice();
    stage.unmap();
    stage.destroy();
    return copy;
  }

  copyBuffer(srcId, dstId, srcOff, dstOff, size, wake = null) {
    const s = this.#buffers.get(srcId), d = this.#buffers.get(dstId);
    if (!s || !d) return -22;
    const sOff = Number(srcOff), dOff = Number(dstOff), len = Number(size);
    const inLastCpu = (s.lastCpuEnd || 0) > (s.lastCpuStart || 0) && sOff >= s.lastCpuStart && (sOff + len) <= s.lastCpuEnd;
    const shadowCopied = (!s.gpuWritten || inLastCpu) && sOff + len <= s.shadow.byteLength && dOff + len <= d.shadow.byteLength;
    if (shadowCopied) {
      d.shadow.set(s.shadow.subarray(sOff, sOff + len), dOff);
      d.lastCpuStart = dOff;
      d.lastCpuEnd = dOff + len;
    }
    // WebGPU copyBufferToBuffer requires 4-byte-aligned offsets and size; for unaligned
    // CPU-staged copies (e.g. R8 glyph sub-rect uploads), upload via aligned writeBuffer.
    if ((sOff & 3) !== 0 || (dOff & 3) !== 0 || (len & 3) !== 0) {
      if (shadowCopied) {
        const aOff = dOff & ~3;
        const end = Math.min(d.size, (dOff + len + 3) & ~3);
        if (end > aOff) this.#device.queue.writeBuffer(d.gpu, aOff, d.shadow.subarray(aOff, end));
        return 0;
      }
    }
    // Batch buffer copy directly into the active CommandEncoder to avoid extra queue.submit() calls.
    this.endRenderPass();
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    s.encGen = this.#encGen;
    d.encGen = this.#encGen;
    const aSrc = sOff & ~3, aDst = dOff & ~3;
    const aLen = Math.min((len + 3) & ~3, (s.gpuSize ?? s.size) - aSrc, (d.gpuSize ?? d.size) - aDst) & ~3;
    if (aLen > 0) {
      if (srcId === dstId) {
        const tmp = this.#device.createBuffer({size: aLen, usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST});
        this.#activeEnc.copyBufferToBuffer(s.gpu, aSrc, tmp, 0, aLen);
        this.#activeEnc.copyBufferToBuffer(tmp, 0, d.gpu, aDst, aLen);
        if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
          this.#device.queue.onSubmittedWorkDone().then(() => tmp.destroy());
        }
      } else {
        this.#activeEnc.copyBufferToBuffer(s.gpu, aSrc, d.gpu, aDst, aLen);
      }
    }
    if (s.gpuWritten && !shadowCopied && len > 0) {
      d.gpuWritten = true;
      d.lastCpuStart = 0; d.lastCpuEnd = 0;
      const off = Number(dstOff) & ~3;
      const rlen = Math.min(len, Math.max(0, d.size - off), 4 * 1024 * 1024);
      if (rlen > 0) {
        this.#pendingReads++;
        this.readBuffer(dstId, off, rlen).then(data => {
          if (data && off + data.byteLength <= d.shadow.byteLength) d.shadow.set(data, off);
        }).catch(() => {}).finally(() => {
          this.#pendingReads--;
          if (this.#pendingReads === 0 && wake) wake();
        });
      }
    }
    return 0;
  }

  createShaderWGSL(id, wgslCode, entryPoints = [], bindings = [], fromSpirv = false) {
    if (wgslCode) {
      if (wgslCode.includes('@builtin(primitive_index)') && !wgslCode.includes('enable primitive_index;') && this.#device.features?.has('primitive-index')) {
        wgslCode = `enable primitive_index;\n${wgslCode}`;
      }
      if (this.#device.features?.has('subgroups') && !wgslCode.includes('enable subgroups;') &&
          /(?:@builtin\s*\(\s*subgroup_(?:invocation_id|size)\s*\)|\b(?:subgroup(?:Add|Mul|Min|Max|And|Or|Xor|All|Any|Ballot|Broadcast|BroadcastFirst|Elect|Shuffle|ShuffleXor|ShuffleUp|ShuffleDown|ExclusiveAdd|ExclusiveMul|InclusiveAdd|InclusiveMul)|quadBroadcast|quadSwap[XY]|quadSwapDiagonal)\s*\()/.test(wgslCode)) {
        wgslCode = `enable subgroups;\n${wgslCode}`;
      }
    }
    const module = this.#device.createShaderModule({code: wgslCode});
    // WebGPU layout:'auto' omits bindings never referenced in the shader body (e.g. the unused
    // companion sampler split from sampler2DMS or texelFetch-only sampler2D).
    const activeBindings = bindings.filter(b => {
      const m = wgslCode.match(new RegExp(`(?:@group\\(${b.group}\\)\\s+@binding\\(${b.binding}\\)|@binding\\(${b.binding}\\)\\s+@group\\(${b.group}\\))\\s+var(?:<[^>]+>)?\\s+(\\w+)`));
      if (!m) return true;
      const refs = wgslCode.match(new RegExp(`\\b${m[1]}\\b`, 'g'));
      return refs && refs.length > 1;
    });
    this.#shaders.set(id, {module, wgsl: wgslCode, entryPoints, bindings: activeBindings, fromSpirv});
    return 0;
  }

  createShaderSPIRV(id, spirvBytes) {
    if (this.#compiler) {
      const res = this.compileSpirvNaga(spirvBytes);
      if (res?.ok && res.wgsl) {
        // WebGPU WGSL does not allow var<push_constant>: strip if unused (e.g. Zink's gfx_pushconst),
        // or lower to a uniform binding if referenced in shader code.
        let wgsl = res.wgsl.replace(/^var<push_constant>\s+(\w+)\s*:\s*([^;]+);\s*\n?/gm, (full, name, type) => {
          const rest = res.wgsl.replace(full, '');
          const used = new RegExp(`\\b${name}\\b`).test(rest);
          return used ? `@group(0) @binding(15) var<uniform> ${name}: ${type};\n` : '';
        });
        // Naga v24 emits scalar `&&` / `||` for SPIR-V OpLogicalAnd/Or on vecN<bool>; WGSL requires `&` / `|`.
        wgsl = wgsl.replace(/(\w+\.[xyzwrgba]{2,4})\s*&&\s*(\w+\.[xyzwrgba]{2,4})/g, '($1 & $2)');
        wgsl = wgsl.replace(/(\(+[^()]*\s&\s[^()]*\)+)\s*&&\s*(\(+[^()]*\s&\s[^()]*\)+)/g, '($1 & $2)');
        return this.createShaderWGSL(id, wgsl, res.entry_points || [], res.bindings || [], true);
      }
      if (res && !res.ok) {
        console.warn('vmia: WebGPUVk naga spv2wgsl failed, falling back:', res.error);
        // Inspect SPIR-V OpEntryPoint execution model (0=Vertex, 4=Fragment, 5=GLCompute)
        // so non-compute shaders never fall back to the compute-only JS translator.
        const u32 = new Uint32Array(spirvBytes.buffer, spirvBytes.byteOffset, spirvBytes.byteLength >> 2);
        let execModel = 5;
        for (let i = 5; i < u32.length;) {
          const op = u32[i] & 0xffff, wc = u32[i] >>> 16;
          if (!wc || i + wc > u32.length) break;
          if (op === 15 && wc >= 3) { execModel = u32[i + 1]; break; }
          i += wc;
        }
        if (execModel === 0) {
          return this.createShaderWGSL(id, '@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }', [], [], true);
        }
        if (execModel === 4) {
          return this.createShaderWGSL(id, '@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(0.0); }', [], [], true);
        }
      }
    }
    const wgsl = spirvToWgsl(spirvBytes);
    return this.createShaderWGSL(id, wgsl);
  }

  destroyShader(id) { this.#shaders.delete(id); }

  createImage(id, width, height, vkFormat = 37, usageBits = 0) {
    let format = vkFormatToWebGPU(vkFormat);
    if (format === 'depth32float-stencil8' && !this.#device.features?.has('depth32float-stencil8')) {
      format = 'depth24plus-stencil8';
    }
    const isStencilOnly = vkFormat === 127;
    const isDepth = format.startsWith('depth') || format === 'stencil8';
    const sampleCount = ((usageBits >>> 28) & 0xf) > 1 ? 4 : 1;
    // All VK_IMAGE_TYPE_1D textures are backed by 2D textures of height=1 (with glsl2wgsl
    // lowering ImageDimension::D1 -> D2) so RenderAttachment, blit, and 1D sampling all work.
    const is1D = false;
    const is3D = ((usageBits & (1 << 25)) !== 0) && sampleCount === 1;
    const STORAGE_FORMATS = new Set([
      'rgba8unorm', 'rgba8snorm', 'rgba8uint', 'rgba8sint',
      'rgba16uint', 'rgba16sint', 'rgba16float',
      'r32uint', 'r32sint', 'r32float',
      'rg32uint', 'rg32sint', 'rg32float',
      'rgba32uint', 'rgba32sint', 'rgba32float',
      ...(this.#device.features?.has('bgra8unorm-storage') ? ['bgra8unorm'] : []),
    ]);
    const isNonRenderable = format.startsWith('bc') || format.endsWith('snorm') || format === 'rgb9e5ufloat';
    const canStorage = sampleCount === 1 && STORAGE_FORMATS.has(format);
    const storageBit = canStorage ? GPUTextureUsage.STORAGE_BINDING : 0;
    const usage = is1D || isNonRenderable
      ? (GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST | storageBit)
      : sampleCount > 1
        ? (GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING |
           GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST)
        : isDepth
          ? (GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING |
             GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST)
          : (GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING |
             GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST | storageBit);
    const w = Math.max(1, width), h = is1D ? 1 : Math.max(1, height);
    const isBc = format.startsWith('bc');
    const texW = isBc ? ((w + 3) & ~3) : w;
    const texH = isBc ? ((h + 3) & ~3) : h;
    const isCube = ((usageBits & (1 << 26)) !== 0) && !is1D && !is3D && sampleCount === 1;
    const reqLayers = is1D ? 1 : Math.max(isCube ? 6 : 1, ((usageBits >>> 12) & 0xFF) + 1);
    const isMsaaArray = sampleCount > 1 && reqLayers > 1;
    const arrayLayers = reqLayers;
    const reqMips = ((usageBits >>> 20) & 0xF) + 1;
    const maxMips = is1D || sampleCount > 1 ? 1 : (Math.floor(Math.log2(Math.max(texW, texH, is3D ? arrayLayers : 1))) + 1);
    const mipLevelCount = Math.max(1, Math.min(reqMips, maxMips));
    const viewFormats = (format === 'rgba8unorm') ? ['rgba8unorm-srgb']
      : (format === 'rgba8unorm-srgb') ? ['rgba8unorm']
      : (format === 'bgra8unorm') ? ['bgra8unorm-srgb']
      : (format === 'bgra8unorm-srgb') ? ['bgra8unorm']
      : undefined;
    const texDesc = {
      dimension: is3D ? '3d' : (is1D ? '1d' : '2d'),
      size: is1D ? [texW] : ((is3D || (!isMsaaArray && arrayLayers > 1)) ? [texW, texH, arrayLayers] : [texW, texH]),
      mipLevelCount,
      format,
      ...(viewFormats ? {viewFormats} : {}),
      sampleCount,
      usage,
    };
    const texture = this.#device.createTexture(texDesc);
    let msaaLayerTextures = null;
    if (isMsaaArray) {
      msaaLayerTextures = [texture];
      for (let l = 1; l < arrayLayers; ++l) {
        msaaLayerTextures.push(this.#device.createTexture(texDesc));
      }
    }
    const view = is3D
      ? texture.createView({dimension: '3d'})
      : (!isMsaaArray && arrayLayers > 1)
        ? texture.createView({dimension: '2d', baseArrayLayer: 0, arrayLayerCount: 1})
        : texture.createView();
    const depthOnlyOpt = (format.startsWith('depth') && format.includes('stencil')) ? {aspect: 'depth-only'} : {};
    const sampleView = is3D
      ? view
      : isCube
        ? texture.createView({dimension: 'cube', ...depthOnlyOpt})
        : (!isMsaaArray && arrayLayers > 1)
          ? texture.createView({dimension: '2d-array', ...depthOnlyOpt})
          : (format.startsWith('depth') && format.includes('stencil'))
            ? texture.createView({aspect: 'depth-only'})
            : texture.createView();
    const isSampledDepth = isDepth && sampleCount === 1 && ((usageBits & 0x84) !== 0);
    this.#images.set(id, {
      id, texture, view, sampleView, msaaLayerTextures,
      width: w, height: h, format, vkFormat, sampleCount, arrayLayers, isCube, is3D, mipLevelCount, mipViews: null,
      dimension: is3D ? '3d' : (is1D ? '1d' : '2d'), boundInBg: false, isSampledDepth, isStencilOnly,
    });
    return 0;
  }

  #getRtView(img, level = 0, layer = 0, fmtOverride = null) {
    if (!img) return null;
    const lvl = Math.max(0, Math.min(level >>> 0, Math.max(0, (img.mipLevelCount || 1) - 1)));
    const lay = Math.max(0, Math.min(layer >>> 0, Math.max(0, (img.arrayLayers || 1) - 1)));
    const useFmt = (fmtOverride && fmtOverride !== img.format) ? fmtOverride : null;
    if (!useFmt && lvl === 0 && lay === 0 && (img.mipLevelCount || 1) <= 1 && (img.arrayLayers || 1) <= 1) return img.view;
    if (!img.rtViews) img.rtViews = new Map();
    const k = `${lvl}:${lay}:${useFmt || ''}`;
    let v = img.rtViews.get(k);
    if (!v) {
      const targetTex = img.msaaLayerTextures ? (img.msaaLayerTextures[lay] || img.texture) : img.texture;
      const desc = img.is3D
        ? {dimension: '3d', baseMipLevel: lvl, mipLevelCount: 1}
        : (!img.msaaLayerTextures && (img.arrayLayers || 1) > 1)
          ? {dimension: '2d', baseMipLevel: lvl, mipLevelCount: 1, baseArrayLayer: lay, arrayLayerCount: 1}
          : {baseMipLevel: lvl, mipLevelCount: 1};
      if (useFmt) {
        desc.format = useFmt;
        if (useFmt.endsWith('-srgb')) {
          desc.usage = GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST;
        }
      }
      v = targetTex.createView(desc);
      img.rtViews.set(k, v);
    }
    return v;
  }

  #getMipView(img, level) {
    return this.#getRtView(img, level, 0);
  }

  destroyImage(id) {
    const img = this.#images.get(id);
    if (img) {
      if (img.boundInBg) this.#evictBindGroups(`:I${id}`);
      this.flushFrame();
      const old = img.texture;
      const extraMsaa = img.msaaLayerTextures ? img.msaaLayerTextures.slice(1) : null;
      if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
        this.#device.queue.onSubmittedWorkDone().then(() => {
          old.destroy();
          if (extraMsaa) for (const t of extraMsaa) t.destroy();
        });
      } else {
        old.destroy();
        if (extraMsaa) for (const t of extraMsaa) t.destroy();
      }
      if (img.depthColorTex) img.depthColorTex.destroy();
      if (img._resolveTex) img._resolveTex.destroy();
      if (img.reinterpMap) {
        for (const re of img.reinterpMap.values()) {
          if (re.tex) re.tex.destroy();
          if (re.buf) re.buf.destroy();
        }
        img.reinterpMap.clear();
      }
      this.#images.delete(id);
    }
  }

  createSampler(id, magFilter = 1, minFilter = 1, addrU = 0, addrV = 0) {
    const f = x => ((x & 0xF) === 0 ? 'nearest' : 'linear');
    const a = x => ((x & 0xFF) === 2 ? 'clamp-to-edge' : (x & 0xFF) === 1 ? 'mirror-repeat' : 'repeat');
    const addrW = (addrU >>> 8) & 0xFF;
    const cmpEn = (magFilter & (1 << 8)) !== 0;
    const cmpOp = (magFilter >>> 12) & 0xF;
    const baseDesc = {
      magFilter: f(magFilter),
      minFilter: f(minFilter),
      mipmapFilter: (minFilter & (1 << 25)) ? f(minFilter >>> 4) : f(minFilter),
      addressModeU: a(addrU),
      addressModeV: a(addrV),
      addressModeW: a(addrW),
    };
    if ((addrV & (1 << 24)) !== 0) {
      const lodMin = ((addrU >>> 16) & 0xFFFF) / 256.0;
      const lodMax = ((addrV >>> 8) & 0xFFFF) / 256.0;
      baseDesc.lodMinClamp = lodMin;
      baseDesc.lodMaxClamp = Math.max(lodMin, lodMax);
    } else if ((minFilter & (1 << 24)) !== 0) {
      const lodScale = (minFilter & (1 << 26)) !== 0 ? 0.25 : 1.0;
      const lodMin = ((minFilter >>> 8) & 0xFF) * lodScale;
      const lodMax = ((minFilter >>> 16) & 0xFF) * lodScale;
      baseDesc.lodMinClamp = lodMin;
      baseDesc.lodMaxClamp = Math.max(lodMin, lodMax);
    }
    const maxAniso = (magFilter >>> 16) & 0xFF;
    if (maxAniso > 1 && baseDesc.magFilter === 'linear' && baseDesc.minFilter === 'linear') {
      baseDesc.mipmapFilter = 'linear';
      baseDesc.maxAnisotropy = Math.min(16, maxAniso);
    }
    const sampler = this.#device.createSampler(baseDesc);
    if (cmpEn) {
      sampler._cmpSampler = this.#device.createSampler({...baseDesc, compare: vkCompareOpToWebGPU(cmpOp)});
    }
    this.#samplers.set(id, sampler);
    return 0;
  }

  destroySampler(id) {
    this.#evictBindGroups(`:S${id}`);
    this.#samplers.delete(id);
  }

  copyBufferToImage(bufId, imgId, width, height, bytesPerRow, dstX = 0, dstY = 0, dstZ = 0, mipLevel = 0) {
    const buf = this.#buffers.get(bufId);
    const img = this.#images.get(imgId);
    if (!buf || !img) return -22;
    const isStencilOnlyCopy = (mipLevel & (1 << 24)) !== 0;
    const isD16DepthCopy = (mipLevel & (1 << 26)) !== 0;
    const rawMip = (mipLevel & 0xFFFFFF) >>> 0;
    if (isStencilOnlyCopy) {
      if (!img.format.includes('stencil')) return 0;
      this.flushFrame();
      const mip = Math.min(rawMip, Math.max(0, (img.mipLevelCount || 1) - 1));
      const bpr = Math.max(bytesPerRow || 0, width);
      const total = bpr * height;
      const origin = [dstX >>> 0, dstY >>> 0, dstZ >>> 0];
      if (buf.shadow && total <= buf.shadow.byteLength && typeof this.#device.queue.writeTexture === 'function') {
        this.#device.queue.writeTexture(
          {texture: img.texture, mipLevel: mip, origin, aspect: 'stencil-only'},
          buf.shadow.subarray(0, total),
          {bytesPerRow: bpr, rowsPerImage: height},
          [width, height, 1],
        );
      }
      return 0;
    }
    if (img.format.startsWith('depth')) {
      return this.#uploadDepthFromBuffer(buf, img, width, height, bytesPerRow, dstX >>> 0, dstY >>> 0, dstZ >>> 0, rawMip, isD16DepthCopy);
    }
    if (img.sampleCount > 1) {
      // WebGPU forbids COPY_DST on multisampled textures; upload to a 1x staging texture and
      // blit into the MSAA render attachment so all samples receive the uploaded pixels cleanly.
      this.flushFrame();
      const bpp = webgpuFormatBytesPerPixel(img.format);
      const bpr = Math.max(bytesPerRow || 0, width * bpp);
      if (buf.shadow && bpr * height <= buf.shadow.byteLength && typeof this.#device.queue.writeTexture === 'function') {
        const tmpTex = this.#device.createTexture({
          size: [Math.max(1, width), Math.max(1, height)],
          format: img.format,
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
        });
        this.#device.queue.writeTexture(
          {texture: tmpTex},
          buf.shadow.subarray(0, bpr * height),
          {bytesPerRow: bpr, rowsPerImage: height},
          [width, height],
        );
        const msaaKey = `${img.format}:msaa${img.sampleCount}`;
        let pipe = this.#blitPipelines.get(msaaKey);
        if (!pipe) {
          const isU = img.format.endsWith('uint'), isI = img.format.endsWith('sint');
          const wgsl = (isU || isI)
            ? `
              @vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
                let p = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
                return vec4<f32>(p[vi], 0.0, 1.0);
              }
              @group(0) @binding(0) var srcTex: texture_2d<${isU ? 'u32' : 'i32'}>;
              @fragment fn fs(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<${isU ? 'u32' : 'i32'}> {
                return textureLoad(srcTex, vec2<i32>(pos.xy), 0);
              }
            `
            : `
              @vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
                let p = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
                return vec4<f32>(p[vi], 0.0, 1.0);
              }
              @group(0) @binding(0) var srcTex: texture_2d<f32>;
              @fragment fn fs(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
                return textureLoad(srcTex, vec2<i32>(pos.xy), 0);
              }
            `;
          const mod = this.#device.createShaderModule({code: wgsl});
          pipe = this.#device.createRenderPipeline({
            layout: 'auto',
            vertex: {module: mod, entryPoint: 'vs'},
            fragment: {module: mod, entryPoint: 'fs', targets: [{format: img.format}]},
            primitive: {topology: 'triangle-list'},
            multisample: {count: img.sampleCount},
          });
          this.#blitPipelines.set(msaaKey, pipe);
        }
        const bg = this.#device.createBindGroup({
          layout: pipe.getBindGroupLayout(0),
          entries: [{binding: 0, resource: tmpTex.createView()}],
        });
        const enc = this.#device.createCommandEncoder();
        const pass = enc.beginRenderPass({
          colorAttachments: [{view: img.view, loadOp: 'load', storeOp: 'store'}],
        });
        pass.setViewport(dstX >>> 0, dstY >>> 0, Math.min(width, img.width), Math.min(height, img.height), 0, 1);
        pass.setPipeline(pipe);
        pass.setBindGroup(0, bg);
        pass.draw(3, 1, 0, 0);
        pass.end();
        this.#device.queue.submit([enc.finish()]);
        if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
          this.#device.queue.onSubmittedWorkDone().then(() => tmpTex.destroy());
        }
      }
      return 0;
    }
    this.flushFrame();
    const is1D = img.dimension === '1d';
    const isBC = img.format.startsWith('bc');
    const h = is1D ? 1 : height;
    const mip = Math.min(rawMip, Math.max(0, (img.mipLevelCount || 1) - 1));
    const origin = is1D ? [dstX >>> 0] : [dstX >>> 0, dstY >>> 0, dstZ >>> 0];
    if (isBC) {
      const blkBytes = (img.format.startsWith('bc1') || img.format.startsWith('bc4')) ? 8 : 16;
      const bw = Math.max(1, Math.ceil(width / 4));
      const bh = Math.max(1, Math.ceil(h / 4));
      const bpr = Math.max(bytesPerRow || 0, bw * blkBytes);
      const total = bpr * bh;
      const extent = [bw * 4, bh * 4];
      if (buf.shadow && total <= buf.shadow.byteLength && typeof this.#device.queue.writeTexture === 'function') {
        this.#device.queue.writeTexture(
          {texture: img.texture, mipLevel: mip, origin},
          buf.shadow.subarray(0, total),
          {bytesPerRow: bpr, rowsPerImage: bh},
          extent,
        );
        return 0;
      }
      const enc = this.#device.createCommandEncoder();
      enc.copyBufferToTexture(
        {buffer: buf.gpu, bytesPerRow: Math.ceil(bpr / 256) * 256, rowsPerImage: bh},
        {texture: img.texture, mipLevel: mip, origin},
        extent,
      );
      this.#device.queue.submit([enc.finish()]);
      return 0;
    }
    const bpp = webgpuFormatBytesPerPixel(img.format);
    const bpr = Math.max(bytesPerRow || 0, width * bpp);
    const extent = is1D ? [width] : [width, h];
    if (!buf.gpuWritten && buf.shadow && bpr * h <= buf.shadow.byteLength && typeof this.#device.queue.writeTexture === 'function') {
      this.#device.queue.writeTexture(
        {texture: img.texture, mipLevel: mip, origin},
        buf.shadow.subarray(0, bpr * h),
        is1D ? {bytesPerRow: bpr} : {bytesPerRow: bpr, rowsPerImage: h},
        extent,
      );
      return 0;
    }
    const enc = this.#device.createCommandEncoder();
    const alignedBpr = Math.max(256, Math.ceil(bpr / 256) * 256);
    if (h > 1 && bpr !== alignedBpr) {
      // Repack rows on GPU into a 256-byte-aligned scratch buffer so copyBufferToTexture is valid.
      const repacked = this.#device.createBuffer({
        size: alignedBpr * h,
        usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
      });
      const rowCopy = (width * bpp + 3) & ~3;
      for (let row = 0; row < h; ++row) {
        const srcOff = row * bpr;
        if (srcOff + rowCopy <= buf.size) {
          enc.copyBufferToBuffer(buf.gpu, srcOff, repacked, row * alignedBpr, rowCopy);
        }
      }
      enc.copyBufferToTexture(
        {buffer: repacked, bytesPerRow: alignedBpr, rowsPerImage: h},
        {texture: img.texture, mipLevel: mip, origin},
        extent,
      );
      this.#device.queue.submit([enc.finish()]);
      if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
        this.#device.queue.onSubmittedWorkDone().then(() => repacked.destroy());
      }
      return 0;
    }
    enc.copyBufferToTexture(
      {buffer: buf.gpu, ...(h > 1 ? {bytesPerRow: alignedBpr, rowsPerImage: h} : {})},
      {texture: img.texture, mipLevel: mip, origin},
      extent,
    );
    this.#device.queue.submit([enc.finish()]);
    return 0;
  }

  copyImageToBuffer(imgId, bufId, x, y, width, height, bytesPerRow, dstOff = 0, wake = null) {
    const img = this.#images.get(imgId);
    const buf = this.#buffers.get(bufId);
    if (!img || !buf) return -22;
    this.flushFrame();
    const rawX = x >>> 0;
    const rawY = y >>> 0;
    const oz = (rawX >>> 16) & 0xFFFF;
    const mip = Math.min((rawY >>> 16) & 0xFFFF, Math.max(0, (img.mipLevelCount || 1) - 1));
    const mipW = Math.max(1, img.width >>> mip);
    const mipH = Math.max(1, img.height >>> mip);
    const ox = Math.min(rawX & 0xFFFF, mipW);
    const oy = Math.min(rawY & 0xFFFF, mipH);
    const w = Math.min(width >>> 0, mipW - ox);
    const h = Math.min(height >>> 0, mipH - oy);
    if (w === 0 || h === 0) return 0;
    const layer = Math.min(oz, Math.max(0, (img.arrayLayers || 1) - 1));
    // WebGPU forbids copyTextureToBuffer(aspect: 'depth-only') on depth24plus and depth24plus-stencil8.
    // Read back depth via a fullscreen r32float render pass and pack into D24_UNORM_S8/X8_D24 (u32) or D16_UNORM_S8 (u16).
    const isDepth24Readback =
      img.format === 'depth24plus' ||
      (img.format === 'depth24plus-stencil8' && !img.isStencilOnly && !(bytesPerRow > 0 && bytesPerRow < w * 2));
    if (isDepth24Readback && typeof this.#device.createRenderPipeline === 'function') {
      if (!this.#depthReadbackPipe) {
        const mod = this.#device.createShaderModule({
          code: `
            @group(0) @binding(0) var srcDepth: texture_depth_2d;
            @group(0) @binding(1) var<uniform> ofs: vec4<i32>;
            @vertex fn vs(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
              var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
              return vec4<f32>(p[vid], 0.0, 1.0);
            }
            @fragment fn fs(@builtin(position) pos: vec4<f32>) -> @location(0) f32 {
              let c = vec2<i32>(i32(pos.x) + ofs.x, i32(pos.y) + ofs.y);
              return textureLoad(srcDepth, c, 0);
            }
          `,
        });
        this.#depthReadbackPipe = this.#device.createRenderPipeline({
          layout: 'auto',
          vertex: {module: mod, entryPoint: 'vs'},
          fragment: {module: mod, entryPoint: 'fs', targets: [{format: 'r32float'}]},
          primitive: {topology: 'triangle-list'},
        });
      }
      const isD16 = img.vkFormat === 128; // VK_FORMAT_D16_UNORM_S8_UINT
      const dstBpp = isD16 ? 2 : 4;
      const rowBytes = w * dstBpp;
      let bpr = Math.max(bytesPerRow >>> 0, rowBytes);
      if (h > 1 && bpr > rowBytes && (dstOff >>> 0) + (h - 1) * bpr + rowBytes > buf.shadow.byteLength) {
        bpr = rowBytes;
      }
      const alignedF32Bpr = Math.max(256, Math.ceil((w * 4) / 256) * 256);
      const stageSize = alignedF32Bpr * h;
      const tmpTex = this.#device.createTexture({
        size: [w, h],
        format: 'r32float',
        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC,
      });
      const ubo = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
      this.#device.queue.writeBuffer(ubo, 0, new Int32Array([ox, oy, 0, 0]));
      const srcView = img.texture.createView({
        dimension: '2d',
        aspect: 'depth-only',
        baseMipLevel: mip,
        mipLevelCount: 1,
        baseArrayLayer: layer,
        arrayLayerCount: 1,
      });
      const bg = this.#device.createBindGroup({
        layout: this.#depthReadbackPipe.getBindGroupLayout(0),
        entries: [
          {binding: 0, resource: srcView},
          {binding: 1, resource: {buffer: ubo}},
        ],
      });
      const stage = this.#device.createBuffer({
        size: stageSize,
        usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
      });
      const enc = this.#device.createCommandEncoder();
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: tmpTex.createView(),
          loadOp: 'clear',
          storeOp: 'store',
          clearValue: {r: 0, g: 0, b: 0, a: 0},
        }],
      });
      pass.setPipeline(this.#depthReadbackPipe);
      pass.setBindGroup(0, bg);
      pass.draw(3, 1, 0, 0);
      pass.end();
      enc.copyTextureToBuffer(
        {texture: tmpTex},
        {buffer: stage, bytesPerRow: alignedF32Bpr, rowsPerImage: h},
        [w, h, 1],
      );
      this.#device.queue.submit([enc.finish()]);
      const off = dstOff >>> 0;
      buf.gpuWritten = true;
      if (typeof stage.mapAsync === 'function') {
        this.#pendingReads++;
        stage.mapAsync(globalThis.GPUMapMode ? GPUMapMode.READ : 1).then(() => {
          const mapped = new DataView(stage.getMappedRange(0, stageSize));
          const dstDv = new DataView(buf.shadow.buffer, buf.shadow.byteOffset, buf.shadow.byteLength);
          for (let row = 0; row < h; ++row) {
            const srcRow = row * alignedF32Bpr;
            const dstRow = off + row * bpr;
            if (dstRow + rowBytes > buf.shadow.byteLength) continue;
            for (let col = 0; col < w; ++col) {
              const d = Math.min(1.0, Math.max(0.0, mapped.getFloat32(srcRow + col * 4, true)));
              if (isD16) {
                dstDv.setUint16(dstRow + col * 2, Math.round(d * 65535.0) & 0xFFFF, true);
              } else {
                dstDv.setUint32(dstRow + col * 4, (Math.round(d * 16777215.0) & 0x00FFFFFF) >>> 0, true);
              }
            }
          }
          const aOff = off & ~3;
          const end = Math.min(buf.size, (off + (h - 1) * bpr + rowBytes + 3) & ~3);
          if (end > aOff && end <= buf.shadow.byteLength) {
            this.#device.queue.writeBuffer(buf.gpu, aOff, buf.shadow.subarray(aOff, end));
          }
          if (typeof stage.unmap === 'function') stage.unmap();
        }).catch(() => {}).finally(() => {
          stage.destroy();
          tmpTex.destroy();
          ubo.destroy();
          this.#pendingReads--;
          if (this.#pendingReads === 0 && wake) wake();
        });
      } else {
        stage.destroy();
        tmpTex.destroy();
        ubo.destroy();
      }
      return 0;
    }
    const isDsFormat = img.format.startsWith('depth') || img.format === 'stencil8';
    const dsSubRect = isDsFormat && (ox > 0 || oy > 0 || w < mipW || h < mipH);
    const copySrc = {texture: img.texture, mipLevel: mip, origin: dsSubRect ? [0, 0, layer] : [ox, oy, layer]};
    if (img.format === 'depth24plus-stencil8') {
      copySrc.aspect = 'stencil-only';
    } else if (img.format === 'depth32float-stencil8') {
      copySrc.aspect = (bytesPerRow > 0 && bytesPerRow < w * 4) ? 'stencil-only' : 'depth-only';
    }
    const isBc = img.format.startsWith('bc');
    const bpp = copySrc.aspect === 'stencil-only' ? 1 : webgpuFormatBytesPerPixel(img.format);
    const blkBytes = isBc ? ((img.format.startsWith('bc1-') || img.format.startsWith('bc4-')) ? 8 : 16) : bpp;
    const bw = isBc ? Math.max(1, (w + 3) >>> 2) : w;
    const rows = isBc ? Math.max(1, (h + 3) >>> 2) : h;
    const copyW = dsSubRect ? mipW : (isBc ? bw * 4 : w);
    const copyH = dsSubRect ? mipH : (isBc ? rows * 4 : h);
    const stageRows = dsSubRect ? mipH : rows;
    const rowBytes = bw * blkBytes;
    let bpr = Math.max(bytesPerRow >>> 0, rowBytes);
    if (rows > 1 && bpr > rowBytes && (dstOff >>> 0) + (rows - 1) * bpr + rowBytes > buf.shadow.byteLength) {
      bpr = rowBytes;
    }
    const alignedBpr = Math.max(256, Math.ceil((dsSubRect ? mipW * bpp : bpr) / 256) * 256);
    const stageSize = alignedBpr * stageRows;
    const enc = this.#device.createCommandEncoder();
    if (typeof enc.copyTextureToBuffer !== 'function') return 0;
    const canReuse = !this.#readbackStageBusy && stageSize <= 65536;
    let stage;
    if (canReuse) {
      if (!this.#readbackStageBuf || this.#readbackStageSize < stageSize) {
        if (this.#readbackStageBuf) this.#readbackStageBuf.destroy();
        this.#readbackStageSize = Math.max(4096, stageSize);
        this.#readbackStageBuf = this.#device.createBuffer({
          size: this.#readbackStageSize,
          usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
        });
      }
      this.#readbackStageBusy = true;
      stage = this.#readbackStageBuf;
    } else {
      stage = this.#device.createBuffer({
        size: stageSize,
        usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
      });
    }
    enc.copyTextureToBuffer(
      copySrc,
      {buffer: stage, bytesPerRow: alignedBpr, rowsPerImage: stageRows},
      [copyW, copyH, 1],
    );
    const off = dstOff >>> 0;
    const srcXOff = dsSubRect ? ox * bpp : 0;
    const srcYOff = dsSubRect ? oy : 0;
    // Synchronously update buf.gpu in command-buffer order so subsequent GPU ops in the same
    // submission (e.g. barrier.write_copy_image_to_buffer_read_*) see the copied data immediately.
    let gpuCopied = false;
    let gpuTmpStage = null;
    if (typeof enc.copyBufferToBuffer === 'function' && (rowBytes & 3) === 0 && (srcXOff & 3) === 0 && (off & 3) === 0 && (bpr & 3) === 0) {
      const dstEnd = off + (rows > 0 ? (rows - 1) * bpr + rowBytes : 0);
      if (dstEnd <= buf.size) {
        if (!dsSubRect && bpr === alignedBpr && off + stageSize <= buf.size) {
          enc.copyTextureToBuffer(
            copySrc,
            {buffer: buf.gpu, offset: off, bytesPerRow: alignedBpr, rowsPerImage: stageRows},
            [copyW, copyH, 1],
          );
          gpuCopied = true;
        } else {
          gpuTmpStage = this.#device.createBuffer({
            size: stageSize,
            usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.COPY_SRC,
          });
          enc.copyTextureToBuffer(
            copySrc,
            {buffer: gpuTmpStage, bytesPerRow: alignedBpr, rowsPerImage: stageRows},
            [copyW, copyH, 1],
          );
          for (let row = 0; row < rows; ++row) {
            enc.copyBufferToBuffer(
              gpuTmpStage,
              (srcYOff + row) * alignedBpr + srcXOff,
              buf.gpu,
              off + row * bpr,
              rowBytes,
            );
          }
          gpuCopied = true;
        }
      }
    }
    this.#device.queue.submit([enc.finish()]);
    buf.gpuWritten = true;
    buf.lastCpuStart = 0; buf.lastCpuEnd = 0;
    if (typeof stage.mapAsync === 'function') {
      this.#pendingReads++;
      stage.mapAsync(globalThis.GPUMapMode ? GPUMapMode.READ : 1).then(() => {
        const mapped = new Uint8Array(stage.getMappedRange(0, stageSize));
        for (let row = 0; row < rows; ++row) {
          const dstStart = off + row * bpr;
          const srcStart = (srcYOff + row) * alignedBpr + srcXOff;
          if (dstStart + rowBytes <= buf.shadow.byteLength) {
            buf.shadow.set(mapped.subarray(srcStart, srcStart + rowBytes), dstStart);
          }
        }
        if (!gpuCopied) {
          const aOff = off & ~3;
          const end = Math.min(buf.size, (off + (rows - 1) * bpr + rowBytes + 3) & ~3);
          if (end > aOff && end <= buf.shadow.byteLength) {
            this.#device.queue.writeBuffer(buf.gpu, aOff, buf.shadow.subarray(aOff, end));
          }
        }
        if (typeof stage.unmap === 'function') stage.unmap();
      }).catch(() => {}).finally(() => {
        if (gpuTmpStage) gpuTmpStage.destroy();
        if (canReuse) this.#readbackStageBusy = false;
        else stage.destroy();
        this.#pendingReads--;
        if (this.#pendingReads === 0 && wake) wake();
      });
    } else {
      if (gpuTmpStage) gpuTmpStage.destroy();
      if (canReuse) this.#readbackStageBusy = false;
      else stage.destroy();
    }
    return 0;
  }

  #remapHighBindings(sources) {
    const limit = Math.min(900, (this.#device.limits?.maxBindingsPerBindGroup || 1000) - 1);
    const seen = new Map();
    let anyHigh = false;
    for (const src of sources) {
      if (!src) continue;
      for (const m of src.matchAll(/@group\((\d+)\)\s+@binding\((\d+)\)/g)) {
        const g = Number(m[1]), b = Number(m[2]);
        let set = seen.get(g);
        if (!set) { set = new Set(); seen.set(g, set); }
        set.add(b);
        if (b >= limit) anyHigh = true;
      }
    }
    if (!anyHigh) return {remap: null, sources};
    const remap = new Map();
    for (const [g, bSet] of seen) {
      const used = new Set([...bSet].filter(b => b < limit));
      const highs = [...bSet].filter(b => b >= limit).sort((a, b) => a - b);
      let next = 0;
      const alloc = () => {
        while (used.has(next) || used.has(next + 512)) next++;
        used.add(next);
        return next++;
      };
      for (const hb of highs) {
        if (hb >= 512 && remap.has(`${g}:${hb - 512}`)) {
          const sNew = remap.get(`${g}:${hb - 512}`) + 512;
          used.add(sNew);
          remap.set(`${g}:${hb}`, sNew);
        } else {
          remap.set(`${g}:${hb}`, alloc());
        }
      }
    }
    const rewrite = src => (src ? src.replace(/@group\((\d+)\)\s+@binding\((\d+)\)/g, (full, gs, bs) => {
      const nb = remap.get(`${gs}:${bs}`);
      return nb !== undefined ? `@group(${gs}) @binding(${nb})` : full;
    }) : src);
    return {remap, sources: sources.map(rewrite)};
  }

  createGraphicsPipeline(id, desc) {
    const vs = this.#shaders.get(desc.vsShaderId);
    const fs = desc.fsShaderId ? this.#shaders.get(desc.fsShaderId) : null;
    if (!vs || (desc.fsShaderId && !fs)) return -22;
    // WebGPU strictly requires VS outputs and FS inputs at each @location(N) to match in
    // presence, component count, and @interpolate qualifier, whereas Vulkan/OpenGL allow
    // wider VS outputs (e.g. vec4 -> vec3), differing flat qualifiers, or unlinked FS inputs.
    let vsMod = vs.module;
    let fsMod = fs ? fs.module : null;
    let vsCode = vs.wgsl;
    let fsWgsl = fs ? fs.wgsl : ''; // the fragment shader's WGSL as each step below has patched it
    if (vs.wgsl && fs && fs.wgsl) {
      let fsCode = fs.wgsl;
      // 1. Collect VS outputs: loc -> { type, flat }
      const vsOuts = new Map();
      const vsFnIdx = vsCode.indexOf('@vertex');
      const vsRetMatch = (vsFnIdx >= 0 ? vsCode.slice(vsFnIdx) : vsCode).match(/->\s*(\w+)/);
      let vsOutStructName = null;
      if (vsRetMatch) {
        const sm = vsCode.match(new RegExp(`struct\\s+${vsRetMatch[1]}\\s*\\{([^}]*)\\}`));
        if (sm) {
          vsOutStructName = vsRetMatch[1];
          for (const m of sm[1].matchAll(/@location\((\d+)\)\s*(?:@interpolate\(([^)]+)\)\s*)?\w+\s*:\s*([^,\n}]+)/g)) {
            vsOuts.set(Number(m[1]), {type: m[3].trim(), flat: (m[2] || '').includes('flat')});
          }
        }
      }
      // 2. Inspect FS @fragment entry-point parameters
      const fsFlatLocs = new Set();
      const fsLinearLocs = new Set();
      const fsFnMatch = fsCode.match(/(@fragment[\s\S]*?fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
      if (fsFnMatch) {
        const paramsStr = fsFnMatch[2];
        const params = [];
        let depth = 0, cur = '';
        for (let ci = 0; ci < paramsStr.length; ++ci) {
          const ch = paramsStr[ci];
          if (ch === '(' || ch === '<') depth++;
          else if (ch === ')' || ch === '>') depth--;
          if (ch === ',' && depth === 0) { if (cur.trim()) params.push(cur); cur = ''; }
          else cur += ch;
        }
        if (cur.trim()) params.push(cur);
        const newParams = [];
        const injectedLets = [];
        const compCount = t => (t.startsWith('vec4<') ? 4 : t.startsWith('vec3<') ? 3 : t.startsWith('vec2<') ? 2 : 1);
        const elemType = t => { const em = t.match(/<(\w+)>/); return em ? em[1] : t; };
        const parsedParams = params.map(p => {
          const pm = p.match(/^\s*@location\((\d+)\)\s*(?:@interpolate\(([^)]+)\)\s*)?(\w+)\s*:\s*([\s\S]+?)\s*$/);
          return pm ? {raw: p, loc: Number(pm[1]), interp: pm[2] || '', pname: pm[3], ptype: pm[4].trim()} : {raw: p};
        });
        // Pass 1: record promoted base inputs so Mesa Zink Component-split varyings (e.g.
        // `slot_33_: vec3<f32>` + `slot_33_c3_: f32` packed into VS `@location(1) vec4<f32>`)
        // can slice their exact lanes from the widened base varying instead of being zeroed.
        const baseInputs = new Map(); // baseName -> { inName, voutType }
        for (const pp of parsedParams) {
          if (pp.loc === undefined) continue;
          const vout = vsOuts.get(pp.loc);
          if (vout && compCount(vout.type) > compCount(pp.ptype) && elemType(vout.type) === elemType(pp.ptype)) {
            baseInputs.set(pp.pname, {inName: `_vmia_in_${pp.pname}`, voutType: vout.type});
          } else if (vout) {
            baseInputs.set(pp.pname, {inName: pp.pname, voutType: vout.type});
          }
        }
        let fsChanged = false;
        for (const pp of parsedParams) {
          if (pp.loc === undefined) { newParams.push(pp.raw); continue; }
          const {loc, interp, pname, ptype} = pp;
          if (interp.includes('flat')) fsFlatLocs.add(loc);
          else if (interp.includes('linear')) fsLinearLocs.add(loc);
          const vout = vsOuts.get(loc);
          const compMatch = pname.match(/^(.+)_c([123])_$/);
          if (!vout) {
            if (loc === 15 && (desc.topology ?? 3) === 0) {
              // @location(15) is lowered BuiltIn::PointCoord; VS output is injected by #makePointSpriteVertexShader.
              newParams.push(pp.raw);
              continue;
            }
            if (compMatch) {
              const baseName = `${compMatch[1]}_`;
              const startComp = Number(compMatch[2]);
              const nc = compCount(ptype);
              const bi = baseInputs.get(baseName);
              if (bi && startComp + nc <= compCount(bi.voutType)) {
                const swz = 'xyzw'.slice(startComp, startComp + nc);
                const expr = elemType(bi.voutType) === elemType(ptype)
                  ? `${bi.inName}.${swz}`
                  : `bitcast<${ptype}>(${bi.inName}.${swz})`;
                injectedLets.push(`    let ${pname}: ${ptype} = ${expr};`);
                fsChanged = true;
                continue;
              }
            }
            // FS reads @location(loc) that VS does not output: replace with zero constant
            const z = elemType(ptype) === 'f32' ? '0.0' : elemType(ptype) === 'u32' ? '0u' : '0i';
            injectedLets.push(`    let ${pname}: ${ptype} = ${ptype}(${z});`);
            fsChanged = true;
            continue;
          }
          if (vout && (compCount(vout.type) !== compCount(ptype) || elemType(vout.type) !== elemType(ptype))) {
            const nc = compCount(ptype);
            const vnc = compCount(vout.type);
            const interpAttr = interp ? `@interpolate(${interp}) ` : (elemType(vout.type) !== 'f32' ? '@interpolate(flat) ' : '');
            newParams.push(`@location(${loc}) ${interpAttr}_vmia_in_${pname}: ${vout.type}`);
            let srcExpr = `_vmia_in_${pname}`;
            if (vnc > nc) {
              const startComp = compMatch ? Number(compMatch[2]) : 0;
              const swz = (startComp + nc <= vnc)
                ? 'xyzw'.slice(startComp, startComp + nc)
                : (nc === 3 ? 'xyz' : nc === 2 ? 'xy' : 'x');
              srcExpr = `${srcExpr}.${swz}`;
            } else if (vnc < nc) {
              const z = elemType(vout.type) === 'f32' ? '0.0' : elemType(vout.type) === 'u32' ? '0u' : '0i';
              const pad = Array(nc - vnc).fill(z).join(', ');
              srcExpr = `vec${nc}<${elemType(vout.type)}>(${srcExpr}, ${pad})`;
            }
            const castExpr = elemType(vout.type) !== elemType(ptype)
              ? `bitcast<${ptype}>(${srcExpr})`
              : srcExpr;
            injectedLets.push(`    let ${pname}: ${ptype} = ${castExpr};`);
            fsChanged = true;
            continue;
          }
          newParams.push(pp.raw);
        }
        // If VS lowered BuiltIn::ClipDistance (12/13) or BuiltIn::CullDistance (10/11), inject fragment discard checks.
        for (const [marker, l1, l2, pfx] of [
          ['/*_vmia_clip*/', 12, 13, '_vmia_clip'],
          ['/*_vmia_cull*/', 10, 11, '_vmia_cull'],
        ]) {
          if (!vsCode.includes(marker)) continue;
          for (const [loc, pnameDef] of [[l1, pfx], [l2, `${pfx}2`]]) {
            const cOut = vsOuts.get(loc);
            if (!cOut) continue;
            const existing = newParams.find(p => p.includes(`@location(${loc})`));
            if (!existing) {
              newParams.push(`@location(${loc}) ${pnameDef}: ${cOut.type}`);
              const cond = cOut.type.startsWith('vec') ? `any(${pnameDef} < ${cOut.type}(0.0))` : `${pnameDef} < 0.0`;
              injectedLets.push(`    if (${cond}) { discard; }`);
              fsChanged = true;
            } else {
              const nm = existing.match(/(\w+)\s*:\s*([\w<>]+)\s*$/);
              if (nm) {
                const cond = nm[2].startsWith('vec') ? `any(${nm[1]} < ${nm[2]}(0.0))` : `${nm[1]} < 0.0`;
                injectedLets.push(`    if (${cond}) { discard; }`);
                fsChanged = true;
              }
            }
          }
        }
        if (fsChanged) {
          fsCode = fsCode.replace(fsFnMatch[0], `${fsFnMatch[1]}${newParams.join(', ')}${fsFnMatch[3]}\n${injectedLets.join('\n')}\n`);
          fsMod = this.#device.createShaderModule({code: fsCode});
          fsWgsl = fsCode;
        }
      }
      // 3. Reconcile VS @interpolate(flat / linear) with FS input qualifiers for float outputs
      if (vsOutStructName) {
        const sm = vsCode.match(new RegExp(`(struct\\s+${vsOutStructName}\\s*\\{)([^}]*)(\\})`));
        if (sm) {
          const patchedBody = sm[2].replace(
            /@location\((\d+)\)\s*(?:@interpolate\(([^)]+)\)\s*)?(\w+\s*:\s*(?:vec\d<f32>|f32))/g,
            (full, locStr, interp, decl) => {
              const loc = Number(locStr);
              const wantFlat = fsFlatLocs.has(loc);
              const wantLin = fsLinearLocs.has(loc);
              const hasFlat = (interp || '').includes('flat');
              const hasLin = (interp || '').includes('linear');
              if (wantFlat === hasFlat && wantLin === hasLin) return full;
              if (wantFlat) return `@location(${loc}) @interpolate(flat) ${decl}`;
              if (wantLin) return `@location(${loc}) @interpolate(linear) ${decl}`;
              return `@location(${loc}) ${decl}`;
            },
          );
          if (patchedBody !== sm[2]) {
            vsCode = vsCode.replace(sm[0], `${sm[1]}${patchedBody}${sm[3]}`);
            vsMod = this.#device.createShaderModule({code: vsCode});
          }
        }
      }
      // 4. Reconcile VS inputs split across non-contiguous SPIR-V Components (e.g. attr.x + attr.w
      // where glsl2wgsl reassigned the second Component to a synthetic location not in VertexState)
      if (vsCode && desc.vertexBuffers && desc.vertexBuffers.length > 0) {
        const vbLocs = new Set();
        for (const vb of desc.vertexBuffers) {
          if (vb && vb.attributes) for (const a of vb.attributes) vbLocs.add(a.shaderLocation);
        }
        const vsFnMatch = vsCode.match(/(@vertex\s+fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
        if (vsFnMatch && vsFnMatch[2].includes('_c')) {
          const vParams = [];
          {
            let d = 0, st = 0;
            const s = vsFnMatch[2];
            for (let i = 0; i < s.length; ++i) {
              const ch = s[i];
              if (ch === '(' || ch === '<') d++;
              else if (ch === ')' || ch === '>') d--;
              else if (ch === ',' && d === 0) { vParams.push(s.slice(st, i).trim()); st = i + 1; }
            }
            if (s.slice(st).trim()) vParams.push(s.slice(st).trim());
          }
          const parsedV = vParams.map(raw => {
            const m = raw.match(/@location\((\d+)\)[\s\S]*?\b(\w+)\s*:\s*([\w<>]+)/);
            return m ? {raw, loc: Number(m[1]), pname: m[2], ptype: m[3]} : {raw};
          });
          const orphanComps = parsedV.filter(p => p.loc !== undefined && !vbLocs.has(p.loc) && /^(.+)_c([123])_$/.test(p.pname));
          if (orphanComps.length > 0) {
            const widenBases = new Map(); // baseName -> {scalar, loc}
            for (const oc of orphanComps) {
              const cm = oc.pname.match(/^(.+)_c([123])_$/);
              const baseName = `${cm[1]}_`;
              const baseP = parsedV.find(p => p.pname === baseName && vbLocs.has(p.loc));
              if (baseP) widenBases.set(baseName, {scalar: elemType(baseP.ptype), loc: baseP.loc, origType: baseP.ptype});
            }
            if (widenBases.size > 0) {
              const newVP = [];
              const vLets = [];
              for (const p of parsedV) {
                if (p.pname && widenBases.has(p.pname)) {
                  const info = widenBases.get(p.pname);
                  newVP.push(`@location(${p.loc}) _vmia_v4_${p.pname}: vec4<${info.scalar}>`);
                  const nc = compCount(info.origType);
                  const swz = nc === 1 ? 'x' : nc === 2 ? 'xy' : nc === 3 ? 'xyz' : 'xyzw';
                  vLets.push(`    let ${p.pname}: ${info.origType} = _vmia_v4_${p.pname}.${swz};`);
                  continue;
                }
                const cm = p.pname && !vbLocs.has(p.loc) ? p.pname.match(/^(.+)_c([123])_$/) : null;
                if (cm && widenBases.has(`${cm[1]}_`)) {
                  const baseName = `${cm[1]}_`;
                  const startC = Number(cm[2]);
                  const nc = compCount(p.ptype);
                  const swz = 'xyzw'.slice(startC, startC + nc);
                  vLets.push(`    let ${p.pname}: ${p.ptype} = _vmia_v4_${baseName}.${swz};`);
                  continue;
                }
                newVP.push(p.raw);
              }
              vsCode = vsCode.replace(vsFnMatch[0], `${vsFnMatch[1]}${newVP.join(', ')}${vsFnMatch[3]}\n${vLets.join('\n')}\n`);
              vsMod = this.#device.createShaderModule({code: vsCode});
            }
          }
        }
      }
      // 6. Unpack GL_INT_2_10_10_10_REV (VK_FORMAT_A2B10G10R10_SNORM_PACK32 = 65) from uint32 in VS
      if (desc.snorm10VertLocs && desc.snorm10VertLocs.length > 0 && vsCode) {
        const s10Set = new Set(desc.snorm10VertLocs);
        const vsFnMatch = vsCode.match(/(@vertex\s+fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
        if (vsFnMatch) {
          const lets = [];
          const newP = vsFnMatch[2].replace(
            /@location\((\d+)\)\s*(\w+)\s*:\s*(vec[234]<f32>|f32)/g,
            (full, locStr, pname, ptype) => {
              if (!s10Set.has(Number(locStr))) return full;
              const raw = `_vmia_s10_${pname}`;
              const swz = ptype === 'vec4<f32>' ? '' : ptype === 'vec3<f32>' ? '.xyz' : ptype === 'vec2<f32>' ? '.xy' : '.x';
              lets.push(
                `    let ${pname}: ${ptype} = max(vec4<f32>(f32(extractBits(i32(${raw}), 0u, 10u)) / 511.0, ` +
                `f32(extractBits(i32(${raw}), 10u, 10u)) / 511.0, ` +
                `f32(extractBits(i32(${raw}), 20u, 10u)) / 511.0, ` +
                `f32(extractBits(i32(${raw}), 30u, 2u))), vec4<f32>(-1.0))${swz};`,
              );
              return `@location(${locStr}) ${raw}: u32`;
            },
          );
          if (lets.length > 0) {
            vsCode = vsCode.replace(vsFnMatch[0], `${vsFnMatch[1]}${newP}${vsFnMatch[3]}\n${lets.join('\n')}\n`);
            vsMod = this.#device.createShaderModule({code: vsCode});
          }
        }
      }
      // 6b. Unpack GL_UNSIGNED_INT_10F_11F_11F_REV (VK_FORMAT_B10G11R11_UFLOAT_PACK32 = 122) from uint32 in VS
      if (desc.ufloat11VertLocs && desc.ufloat11VertLocs.length > 0 && vsCode) {
        const u11Set = new Set(desc.ufloat11VertLocs);
        const vsFnMatch = vsCode.match(/(@vertex\s+fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
        if (vsFnMatch) {
          const lets = [];
          const newP = vsFnMatch[2].replace(
            /@location\((\d+)\)\s*(\w+)\s*:\s*(vec[234]<f32>|f32)/g,
            (full, locStr, pname, ptype) => {
              if (!u11Set.has(Number(locStr))) return full;
              const raw = `_vmia_u11_${pname}`;
              const swz = ptype === 'vec4<f32>' ? '' : ptype === 'vec3<f32>' ? '.xyz' : ptype === 'vec2<f32>' ? '.xy' : '.x';
              lets.push(
                `    let ${pname}: ${ptype} = vec4<f32>(_vmia_uf11(${raw} & 0x7FFu), _vmia_uf11((${raw} >> 11u) & 0x7FFu), _vmia_uf10((${raw} >> 22u) & 0x3FFu), 1.0)${swz};`,
              );
              return `@location(${locStr}) ${raw}: u32`;
            },
          );
          if (lets.length > 0) {
            const helper =
              `fn _vmia_uf11(u: u32) -> f32 { let e = (u >> 6u) & 31u; let m = u & 63u; if (e == 0u) { return f32(m) * exp2(-20.0); } if (e == 31u) { return bitcast<f32>((255u << 23u) | (m << 17u)); } return bitcast<f32>(((e + 112u) << 23u) | (m << 17u)); }\n` +
              `fn _vmia_uf10(u: u32) -> f32 { let e = (u >> 5u) & 31u; let m = u & 31u; if (e == 0u) { return f32(m) * exp2(-19.0); } if (e == 31u) { return bitcast<f32>((255u << 23u) | (m << 18u)); } return bitcast<f32>(((e + 112u) << 23u) | (m << 18u)); }\n`;
            vsCode = helper + vsCode.replace(vsFnMatch[0], `${vsFnMatch[1]}${newP}${vsFnMatch[3]}\n${lets.join('\n')}\n`);
            vsMod = this.#device.createShaderModule({code: vsCode});
          }
        }
      }
      // 6b2. Convert Vulkan USCALED/SSCALED integer vertex formats to f32 in VS (WebGPU has no *scaled formats)
      if (desc.scaledVertLocs && desc.scaledVertLocs.length > 0 && vsCode) {
        const scMap = new Map(desc.scaledVertLocs.map(x => [x.loc, x]));
        const vsFnMatch = vsCode.match(/(@vertex\s+fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
        if (vsFnMatch) {
          const lets = [];
          const newP = vsFnMatch[2].replace(
            /@location\((\d+)\)\s*(\w+)\s*:\s*(vec[234]<f32>|f32)/g,
            (full, locStr, pname, ptype) => {
              const info = scMap.get(Number(locStr));
              if (!info) return full;
              const raw = `_vmia_sc_${pname}`;
              const sc = info.signed ? 'i32' : 'u32';
              const inTy = info.comps <= 2 ? `vec2<${sc}>` : `vec4<${sc}>`;
              const x = `f32(${raw}.x)`;
              const y = info.comps >= 2 ? `f32(${raw}.y)` : '0.0';
              const z = info.comps >= 3 ? `f32(${raw}.z)` : '0.0';
              const w = info.comps >= 4 ? `f32(${raw}.w)` : '1.0';
              const expr = ptype === 'vec4<f32>' ? `vec4<f32>(${x}, ${y}, ${z}, ${w})`
                : ptype === 'vec3<f32>' ? `vec3<f32>(${x}, ${y}, ${z})`
                : ptype === 'vec2<f32>' ? `vec2<f32>(${x}, ${y})`
                : x;
              lets.push(`    let ${pname}: ${ptype} = ${expr};`);
              return `@location(${locStr}) ${raw}: ${inTy}`;
            },
          );
          if (lets.length > 0) {
            vsCode = vsCode.replace(vsFnMatch[0], `${vsFnMatch[1]}${newP}${vsFnMatch[3]}\n${lets.join('\n')}\n`);
            vsMod = this.#device.createShaderModule({code: vsCode});
          }
        }
      }
      // 6c. Emulated vertex attribute divisor (>1) draws 1 instance at a time with firstInstance=0;
      // offset @builtin(instance_index) by _vmia_draw_params.w so gl_InstanceID/gl_BaseInstance remain exact.
      if ((desc.vertexBuffers || []).some(vb => vb && (vb.divisor || 0) > 1) && vsCode && vsCode.includes('@builtin(instance_index)')) {
        const vsFnMatch = vsCode.match(/(@vertex\s+fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
        if (vsFnMatch) {
          let injected = '';
          const newP = vsFnMatch[2].replace(
            /@builtin\(instance_index\)\s*(\w+)\s*:\s*u32/,
            (_full, pname) => {
              injected = `    let ${pname}: u32 = _vmia_div_ii + _vmia_draw_params.w;\n`;
              return `@builtin(instance_index) _vmia_div_ii: u32`;
            },
          );
          if (injected) {
            const needDecl = !vsCode.includes('_vmia_draw_params');
            const decl = needDecl ? '@group(0) @binding(253) var<uniform> _vmia_draw_params: vec4<u32>;\n' : '';
            vsCode = decl + vsCode.replace(vsFnMatch[0], `${vsFnMatch[1]}${newP}${vsFnMatch[3]}\n${injected}`);
            vsMod = this.#device.createShaderModule({code: vsCode});
          }
        }
      }
      // 5. Swizzle GL_BGRA (VK_FORMAT_B8G8R8A8_UNORM = 44) vertex inputs from unorm8x4 -> .bgra
      if (desc.bgraVertLocs && desc.bgraVertLocs.length > 0 && vsCode) {
        const bgraSet = new Set(desc.bgraVertLocs);
        const vsFnMatch = vsCode.match(/(@vertex\s+fn\s+\w+\s*\()([\s\S]*?)(\)\s*(?:->[\s\S]*?)?\{)/);
        if (vsFnMatch) {
          const lets = [];
          const newP = vsFnMatch[2].replace(
            /@location\((\d+)\)\s*(\w+)\s*:\s*(vec4<f32>)/g,
            (full, locStr, pname, ptype) => {
              if (!bgraSet.has(Number(locStr))) return full;
              lets.push(`    let ${pname}: ${ptype} = _vmia_bgra_${pname}.bgra;`);
              return `@location(${locStr}) _vmia_bgra_${pname}: ${ptype}`;
            },
          );
          if (lets.length > 0) {
            vsCode = vsCode.replace(vsFnMatch[0], `${vsFnMatch[1]}${newP}${vsFnMatch[3]}\n${lets.join('\n')}\n`);
            vsMod = this.#device.createShaderModule({code: vsCode});
          }
        }
      }
    }
    const isDepthOnly = Boolean((desc.depthOnly || !fsMod) && desc.depthFormat);
    const colorCount = isDepthOnly ? 0 : Math.max(1, Math.min(4, desc.colorCount || 1));
    // Check which @location(N) outputs the fragment shader actually writes and their base scalar type;
    // WebGPU requires writeMask: 0 on unmatched targets, forbids blending on int formats, and
    // rejects float fragment outputs bound to integer color targets (e.g. Zink u_blitter on R16Uint).
    const fsOutLocs = new Set();
    const fsOutTypes = new Map(); // loc -> 'float' | 'uint' | 'sint'
    let fsRetStructName = null;
    const baseTypeOf = ty => (ty.includes('u32') ? 'uint' : ty.includes('i32') ? 'sint' : 'float');
    if (fsWgsl) {
      const fnIdx = fsWgsl.indexOf('@fragment');
      const tail = fnIdx >= 0 ? fsWgsl.slice(fnIdx) : fsWgsl;
      const braceIdx = tail.indexOf('{');
      const fnHdr = braceIdx >= 0 ? tail.slice(0, braceIdx) : tail;
      const lm = fnHdr.match(/->\s*@location\((\d+)\)\s*([^\s{]+)/);
      if (lm) {
        const loc = Number(lm[1]);
        fsOutLocs.add(loc);
        fsOutTypes.set(loc, baseTypeOf(lm[2]));
      } else {
        const retStruct = fnHdr.match(/->\s*(\w+)/);
        if (retStruct && !/^(?:vec[234]|mat[234]x[234]|f32|f16|u32|i32|bool)$/.test(retStruct[1])) {
          fsRetStructName = retStruct[1];
          const sm = fsWgsl.match(new RegExp(`struct\\s+${fsRetStructName}\\s*\\{([^}]*)\\}`));
          if (sm) {
            for (const m of sm[1].matchAll(/@location\((\d+)\)[^:]*:\s*([^,\n}]+)/g)) {
              const loc = Number(m[1]);
              fsOutLocs.add(loc);
              fsOutTypes.set(loc, baseTypeOf(m[2]));
            }
          }
        }
      }
    }
    const targets = [];
    for (let i = 0; i < colorCount; ++i) {
      const fmt = vkFormatToWebGPU((desc.colorFormats && desc.colorFormats[i]) || desc.colorFormat || 37);
      const isIntFmt = fmt.endsWith('uint') || fmt.endsWith('sint');
      const bs = desc.blendStates && desc.blendStates[i];
      let blend;
      let writeMask = 0xF;
      if (bs) {
        writeMask = bs.writeMask & 0xF;
        if (bs.blendEnable && !isIntFmt) {
          const cOp = vkBlendOpToWebGPU(bs.colorBlendOp);
          const aOp = vkBlendOpToWebGPU(bs.alphaBlendOp);
          const cMinMax = cOp === 'min' || cOp === 'max';
          const aMinMax = aOp === 'min' || aOp === 'max';
          blend = {
            color: {
              srcFactor: cMinMax ? 'one' : vkBlendFactorToWebGPU(bs.srcColorFactor),
              dstFactor: cMinMax ? 'one' : vkBlendFactorToWebGPU(bs.dstColorFactor),
              operation: cOp,
            },
            alpha: {
              srcFactor: aMinMax ? 'one' : vkBlendFactorToWebGPU(bs.srcAlphaFactor),
              dstFactor: aMinMax ? 'one' : vkBlendFactorToWebGPU(bs.dstAlphaFactor),
              operation: aOp,
            },
          };
        }
      } else if (i === 0 && desc.blend && !isIntFmt) {
        blend = {
          color: {srcFactor: 'src-alpha', dstFactor: 'one-minus-src-alpha', operation: 'add'},
          alpha: {srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add'},
        };
      }
      if ((fsOutLocs.size > 0 && !fsOutLocs.has(i)) || (fsWgsl && fsOutLocs.size === 0)) {
        writeMask = 0;
        blend = undefined;
      }
      targets.push({format: fmt, blend, writeMask});
    }
    if (fsWgsl && targets.length > 0) {
      const targetScalarOf = fmt => (fmt.endsWith('uint') ? 'u32' : fmt.endsWith('sint') ? 'i32' : 'f32');
      const targetBaseOf = fmt => (fmt.endsWith('uint') ? 'uint' : fmt.endsWith('sint') ? 'sint' : 'float');
      const mismatchedLocs = new Map(); // loc -> wantScalar ('f32' | 'u32' | 'i32')
      for (let i = 0; i < targets.length; ++i) {
        if (!fsOutTypes.has(i)) continue;
        const want = targetBaseOf(targets[i].format);
        if (want !== fsOutTypes.get(i)) {
          mismatchedLocs.set(i, targetScalarOf(targets[i].format));
        }
      }
      if (mismatchedLocs.size > 0) {
        let patchedFs = fsWgsl;
        const castExpr = (expr, fromSc, toSc, newTy) =>
          (fromSc !== 'f32' && toSc !== 'f32') ? `bitcast<${newTy}>(${expr})` : `${newTy}(${expr})`;
        if (!fsRetStructName && mismatchedLocs.has(0)) {
          const toSc = mismatchedLocs.get(0);
          const fnIdx = patchedFs.indexOf('@fragment');
          if (fnIdx >= 0) {
            const head = patchedFs.slice(0, fnIdx);
            let body = patchedFs.slice(fnIdx);
            const rm = body.match(/->\s*@location\(0\)\s*(vec([234])<(f32|i32|u32)>|(f32|i32|u32)\b)/);
            if (rm) {
              const fromSc = rm[3] || rm[4];
              const newTy = rm[2] ? `vec${rm[2]}<${toSc}>` : toSc;
              body = body.replace(rm[0], `-> @location(0) ${newTy}`);
              body = body.replace(/return\s+([^;]+);/g, (_, expr) => `return ${castExpr(expr.trim(), fromSc, toSc, newTy)};`);
              patchedFs = head + body;
            }
          }
        } else if (fsRetStructName) {
          const sRe = new RegExp(`(struct\\s+${fsRetStructName}\\s*\\{)([^}]*)(\\})`);
          const sm = patchedFs.match(sRe);
          if (sm) {
            const fields = sm[2].split(',').map(s => s.trim()).filter(Boolean);
            const fieldCasts = new Map(); // fieldIdx -> {fromSc, toSc, newTy}
            const newFields = fields.map((f, fi) => {
              const fm = f.match(/(@location\((\d+)\)[^:]*:\s*)(vec([234])<(f32|i32|u32)>|(f32|i32|u32)\b)/);
              if (!fm) return f;
              const loc = Number(fm[2]);
              const toSc = mismatchedLocs.get(loc);
              if (!toSc) return f;
              const fromSc = fm[5] || fm[6];
              if (fromSc === toSc) return f;
              const newTy = fm[4] ? `vec${fm[4]}<${toSc}>` : toSc;
              fieldCasts.set(fi, {fromSc, toSc, newTy});
              return f.replace(fm[0], `${fm[1]}${newTy}`);
            });
            if (fieldCasts.size > 0) {
              patchedFs = patchedFs.replace(sRe, `${sm[1]}\n    ${newFields.join(',\n    ')},\n${sm[3]}`);
              const splitArgs = str => {
                const args = [];
                let depth = 0, start = 0;
                for (let k = 0; k < str.length; ++k) {
                  const ch = str[k];
                  if (ch === '(' || ch === '<' || ch === '[') depth++;
                  else if (ch === ')' || ch === '>' || ch === ']') depth--;
                  else if (ch === ',' && depth === 0) { args.push(str.slice(start, k).trim()); start = k + 1; }
                }
                const last = str.slice(start).trim();
                if (last) args.push(last);
                return args;
              };
              const retRe = new RegExp(`return\\s+${fsRetStructName}\\(([^;]+)\\);`, 'g');
              patchedFs = patchedFs.replace(retRe, (full, inner) => {
                const args = splitArgs(inner);
                if (args.length !== newFields.length) return full;
                const mapped = args.map((a, fi) => {
                  const c = fieldCasts.get(fi);
                  return c ? castExpr(a, c.fromSc, c.toSc, c.newTy) : a;
                });
                return `return ${fsRetStructName}(${mapped.join(', ')});`;
              });
            }
          }
        }
        if (patchedFs !== fsWgsl) {
          fsMod = this.#device.createShaderModule({code: patchedFs});
          fsWgsl = patchedFs;
        }
      }
      // Unconditionally widen narrower @location(k) fragment outputs (f32/i32/u32/vec2/vec3) to vec4.
      // WebGPU accepts vec4 outputs for any 1/2/3/4-channel color target, whereas fewer output
      // components than target channels is a hard validation error (including after MRT variant swaps).
      {
        let wideFs = fsWgsl;
        const fnIdx = wideFs.indexOf('@fragment');
        if (!fsRetStructName && fnIdx >= 0) {
          const head = wideFs.slice(0, fnIdx);
          let body = wideFs.slice(fnIdx);
          const m = body.match(/->\s*(?:@interpolate\([^)]*\)\s*)?@location\(0\)\s*(?:@interpolate\([^)]*\)\s*)?(vec[23]<(f32|i32|u32)>|(?:f32|i32|u32)\b)/);
          if (m) {
            const fullTy = m[1];
            const sc = m[2] || fullTy;
            const one = sc === 'f32' ? '1.0' : sc === 'u32' ? '1u' : '1i';
            const zero = sc === 'f32' ? '0.0' : sc === 'u32' ? '0u' : '0i';
            const pad = fullTy.startsWith('vec3') ? `, ${one}` : fullTy.startsWith('vec2') ? `, ${zero}, ${one}` : `, ${zero}, ${zero}, ${one}`;
            body = body.replace(m[0], m[0].slice(0, m[0].length - fullTy.length) + `vec4<${sc}>`);
            body = body.replace(/return\s+([^;]+);/g, (_, expr) => `return vec4<${sc}>(${expr}${pad});`);
            wideFs = head + body;
          }
        } else if (fsRetStructName) {
          const stRe = new RegExp(`struct\\s+${fsRetStructName}\\s*\\{([^}]*)\\}`);
          const stM = wideFs.match(stRe);
          if (stM) {
            const rawMembers = [];
            {
              let d = 0, s0 = 0;
              const body = stM[1];
              for (let ci = 0; ci < body.length; ++ci) {
                const ch = body[ci];
                if (ch === '(' || ch === '<') d++;
                else if (ch === ')' || ch === '>') d--;
                else if (ch === ',' && d === 0) {
                  const t = body.slice(s0, ci).trim();
                  if (t) rawMembers.push(t);
                  s0 = ci + 1;
                }
              }
              const tail = body.slice(s0).trim();
              if (tail) rawMembers.push(tail);
            }
            const fields = [];
            let anyNarrow = false;
            const newMembers = rawMembers.map(mem => {
              const fm = mem.match(/^((?:@\w+\([^)]*\)\s*)*)(\w+)\s*:\s*(vec[234]<(?:f32|i32|u32)>|(?:f32|i32|u32)\b)(.*)$/s);
              if (!fm) { fields.push({isNarrow: false}); return mem; }
              const attrs = fm[1], fname = fm[2], fty = fm[3], rest = fm[4];
              const isLoc = attrs.includes('@location(');
              const isNarrow = isLoc && !fty.startsWith('vec4<');
              if (isNarrow) {
                anyNarrow = true;
                const sc = fty.includes('<') ? fty.slice(fty.indexOf('<') + 1, -1) : fty;
                fields.push({fty, sc, isNarrow: true});
                return `${attrs}${fname}: vec4<${sc}>${rest}`;
              }
              fields.push({fty, isNarrow: false});
              return mem;
            });
            if (anyNarrow) {
              wideFs = wideFs.replace(stM[0], `struct ${fsRetStructName} {\n    ${newMembers.join(',\n    ')},\n}`);
              // Rewrite all `StructName(arg0, arg1, ...)` constructor calls, padding narrow args to vec4<sc>.
              const ctorPrefix = `${fsRetStructName}(`;
              let searchFrom = 0;
              while (true) {
                const rp = wideFs.indexOf(ctorPrefix, searchFrom);
                if (rp < 0) break;
                if (rp > 0 && /\w/.test(wideFs[rp - 1])) { searchFrom = rp + ctorPrefix.length; continue; }
                let idx = rp + ctorPrefix.length;
                let depth = 1;
                const args = [];
                let argStart = idx;
                while (idx < wideFs.length && depth > 0) {
                  const ch = wideFs[idx];
                  if (ch === '(' || ch === '<') depth++;
                  else if (ch === ')' || ch === '>') {
                    depth--;
                    if (depth === 0) { args.push(wideFs.slice(argStart, idx).trim()); break; }
                  } else if (ch === ',' && depth === 1) {
                    args.push(wideFs.slice(argStart, idx).trim());
                    argStart = idx + 1;
                  }
                  idx++;
                }
                if (depth === 0 && args.length === fields.length) {
                  const paddedArgs = args.map((a, ai) => {
                    const f = fields[ai];
                    if (!f.isNarrow) return a;
                    const one = f.sc === 'f32' ? '1.0' : f.sc === 'u32' ? '1u' : '1i';
                    const zero = f.sc === 'f32' ? '0.0' : f.sc === 'u32' ? '0u' : '0i';
                    const pad = f.fty.startsWith('vec3') ? `, ${one}` : f.fty.startsWith('vec2') ? `, ${zero}, ${one}` : `, ${zero}, ${zero}, ${one}`;
                    return `vec4<${f.sc}>(${a}${pad})`;
                  });
                  const repl = `${ctorPrefix}${paddedArgs.join(', ')})`;
                  wideFs = wideFs.slice(0, rp) + repl + wideFs.slice(idx + 1);
                  searchFrom = rp + repl.length;
                } else {
                  searchFrom = rp + ctorPrefix.length;
                }
              }
            }
          }
        }
        if (wideFs !== fsWgsl) {
          fsMod = this.#device.createShaderModule({code: wideFs});
          fsWgsl = wideFs;
        }
      }
    }
    const dsFormat = desc.depthFormat ? vkFormatToWebGPU(desc.depthFormat) : null;
    let depthStencil;
    let splitStencilBack = null;
    if (dsFormat) {
      const dsHasDepth = dsFormat.startsWith('depth');
      const initTopo = vkTopologyToWebGPU(desc.topology ?? 3);
      const allowDepthBias = !desc.polygonModeLine && (initTopo === 'triangle-list' || initTopo === 'triangle-strip');
      const depthCompare = desc.depthTest
        ? (desc.depthCompareOp != null ? vkCompareOpToWebGPU(desc.depthCompareOp) : 'less-equal')
        : 'always';
      depthStencil = {
        format: dsFormat,
        ...(dsHasDepth ? {
          // Vulkan spec: when depthTestEnable is VK_FALSE, depth writes are always disabled.
          depthWriteEnabled: Boolean(desc.depthTest && desc.depthWrite),
          depthCompare,
        } : {}),
        ...(allowDepthBias && desc.depthBiasConst ? {depthBias: Math.round(desc.depthBiasConst)} : {}),
        ...(allowDepthBias && desc.depthBiasSlope ? {depthBiasSlopeScale: desc.depthBiasSlope} : {}),
      };
      if (desc.stencilEnable && dsFormat.includes('stencil')) {
        const mkFace = f => ({
          failOp: vkStencilOpToWebGPU(f?.failOp ?? 0),
          passOp: vkStencilOpToWebGPU(f?.passOp ?? 0),
          depthFailOp: vkStencilOpToWebGPU(f?.depthFailOp ?? 0),
          compare: vkCompareOpToWebGPU(f?.compareOp ?? 7),
        });
        depthStencil.stencilFront = mkFace(desc.stencilFront);
        depthStencil.stencilBack = mkFace(desc.stencilBack);
        const rawSrm = (desc.stencilReadMask ?? 0xFF) >>> 0;
        const frontSrm = rawSrm & 0xFF;
        const backSrm = (rawSrm & 0x10000) ? ((rawSrm >>> 8) & 0xFF) : frontSrm;
        const rawSwm = (desc.stencilWriteMask ?? 0xFF) >>> 0;
        const frontSwm = rawSwm & 0xFF;
        const backSwm = (rawSwm & 0x10000) ? ((rawSwm >>> 8) & 0xFF) : frontSwm;
        if (desc.cullMode === 1) {
          // Only back faces are drawn; use back face stencil masks.
          depthStencil.stencilReadMask = backSrm;
          depthStencil.stencilWriteMask = backSwm;
        } else {
          depthStencil.stencilReadMask = frontSrm;
          depthStencil.stencilWriteMask = frontSwm;
          if ((desc.cullMode === 0 || !desc.cullMode) && (frontSwm !== backSwm || frontSrm !== backSrm)) {
            splitStencilBack = {readMask: backSrm, writeMask: backSwm};
          }
        }
      }
    }
    // Clamp vertex attributes whose format size exceeds arrayStride - offset (OpenGL allows
    // binding narrower vertex streams to wider vec4 inputs; WebGPU zero/one-fills missing lanes).
    const vFmtBytes = f => (f === 'unorm10-10-10-2' ? 4
      : f.endsWith('x4') ? (f.startsWith('float32') || f.startsWith('uint32') || f.startsWith('sint32') ? 16 : f.includes('16') ? 8 : 4)
      : f.endsWith('x3') ? 12
      : f.endsWith('x2') ? (f.startsWith('float32') || f.startsWith('uint32') || f.startsWith('sint32') ? 8 : f.includes('16') ? 4 : 2)
      : (f.startsWith('float32') || f.startsWith('uint32') || f.startsWith('sint32') ? 4 : 2));
    const attrBaseOffsets = [];
    const extraVBufs = [];
    const extraVbCopies = [];
    const baseVbLen = (desc.vertexBuffers || []).length;
    const safeVBufs = (desc.vertexBuffers || []).map((vb, vbi) => {
      attrBaseOffsets[vbi] = 0;
      if (!vb || !vb.arrayStride || !vb.attributes) return vb;
      const paddedStride = (vb.arrayStride & 3) !== 0 ? ((vb.arrayStride + 3) & ~3) : vb.arrayStride;
      // Vulkan allows attribute.offset >= arrayStride (e.g. non-interleaved SoA attribute streams in
      // one buffer); WebGPU requires offset < arrayStride, so hoist shared base shifts or split
      // out-of-stride attributes into synthetic vertex buffer slots bound at (off + attr.offset).
      let minOff = Infinity;
      for (const a of vb.attributes) { if (a.offset < minOff) minOff = a.offset; }
      const baseShift = (Number.isFinite(minOff) && minOff >= paddedStride) ? minOff : 0;
      attrBaseOffsets[vbi] = baseShift;
      const attrs = [];
      for (const a of vb.attributes) {
        const relOff = a.offset - baseShift;
        const avail = paddedStride - relOff;
        const minFmtBytes = (a.format.includes('16') || a.format.includes('32') || a.format === 'unorm10-10-10-2') ? 4 : 2;
        if (avail < minFmtBytes) {
          const dstSlot = baseVbLen + extraVBufs.length;
          let fmt = a.format;
          if (vFmtBytes(fmt) > paddedStride) {
            if (fmt.startsWith('float32')) fmt = paddedStride >= 12 ? 'float32x3' : paddedStride >= 8 ? 'float32x2' : 'float32';
            else if (fmt.startsWith('uint32')) fmt = paddedStride >= 12 ? 'uint32x3' : paddedStride >= 8 ? 'uint32x2' : 'uint32';
            else if (fmt.startsWith('sint32')) fmt = paddedStride >= 12 ? 'sint32x3' : paddedStride >= 8 ? 'sint32x2' : 'sint32';
          }
          extraVBufs.push({arrayStride: Math.max(paddedStride, vFmtBytes(fmt)), stepMode: vb.stepMode || 'vertex', attributes: [{...a, offset: 0, format: fmt}]});
          extraVbCopies.push({srcSlot: vbi, dstSlot, extraOffset: a.offset});
          continue;
        }
        let fmt = a.format;
        if (vFmtBytes(fmt) > avail) {
          if (fmt.startsWith('float32')) fmt = avail >= 12 ? 'float32x3' : avail >= 8 ? 'float32x2' : 'float32';
          else if (fmt.startsWith('uint32')) fmt = avail >= 12 ? 'uint32x3' : avail >= 8 ? 'uint32x2' : 'uint32';
          else if (fmt.startsWith('sint32')) fmt = avail >= 12 ? 'sint32x3' : avail >= 8 ? 'sint32x2' : 'sint32';
        }
        attrs.push({...a, offset: relOff, format: fmt});
      }
      return {...vb, arrayStride: paddedStride, attributes: attrs};
    });
    for (const evb of extraVBufs) {
      attrBaseOffsets.push(0);
      safeVBufs.push(evb);
    }
    // Vulkan allows a vertex shader to declare @location(N) inputs not listed in
    // pVertexInputState (reading (0,0,0,1)), whereas WebGPU rejects pipelines with any
    // missing shaderLocation. Synthesize fallback attribute entries for missing slots.
    if (vsCode && safeVBufs.length > 0) {
      const firstVb = safeVBufs.find(vb => vb && Array.isArray(vb.attributes));
      if (firstVb) {
        const presentLocs = new Set();
        for (const vb of safeVBufs) {
          if (vb && vb.attributes) for (const a of vb.attributes) presentLocs.add(a.shaderLocation);
        }
        const vsFnM = vsCode.match(/@vertex\s+fn\s+\w+\s*\(([\s\S]*?)\)\s*(?:->[\s\S]*?)?\{/);
        if (vsFnM) {
          for (const am of vsFnM[1].matchAll(/@location\((\d+)\)[\s\S]*?:\s*([\w<>]+)/g)) {
            const loc = Number(am[1]);
            if (presentLocs.has(loc)) continue;
            const ty = am[2];
            const isU = ty.includes('u32'), isI = ty.includes('i32');
            const base = isU ? 'uint32' : isI ? 'sint32' : 'float32';
            const avail = firstVb.arrayStride || 16;
            const fmt = avail >= 16 ? `${base}x4` : avail >= 12 ? `${base}x3` : avail >= 8 ? `${base}x2` : base;
            firstVb.attributes.push({shaderLocation: loc, format: fmt, offset: 0});
            presentLocs.add(loc);
          }
        }
      }
    }
    const rawTopology = vkTopologyToWebGPU(desc.topology ?? 3);
    const isWireframe = Boolean(desc.polygonModeLine && rawTopology === 'triangle-list');
    const fsUsesPointCoord = Boolean(fsWgsl && fsWgsl.includes('@location(15)'));
    const vsConstPointSize1 = Boolean(
      vsCode && !fsUsesPointCoord && vsCode.includes('@location(14)') &&
      (() => {
        const m = vsCode.match(/@location\(14\)\s+(\w+)\s*:/);
        if (!m) return false;
        const field = m[1];
        const assigns = [...vsCode.matchAll(new RegExp(`\\.${field}\\s*=\\s*([^;]+);`, 'g'))];
        return assigns.length > 0 && assigns.every(a => a[1].trim() === '1f' || a[1].trim() === '1.0' || a[1].trim() === '1.0f');
      })()
    );
    const isPointSprite = Boolean(rawTopology === 'point-list' && vsCode && ((vsCode.includes('@location(14)') && !vsConstPointSize1) || fsUsesPointCoord));
    let ptVsMod = null;
    if (isPointSprite) {
      const ptCode = this.#makePointSpriteVertexShader(vsCode, desc.vsEntry || 'main');
      if (ptCode) ptVsMod = this.#device.createShaderModule({code: ptCode});
    }
    const isTriangleFan = (desc.topology ?? 3) === 5;
    const hasFlatLast = Boolean(desc.provokingVertexLast && fsWgsl && fsWgsl.includes('@interpolate(flat') && !ptVsMod && !isWireframe);
    const flatLastMode = !hasFlatLast ? null
      : isTriangleFan ? 'tri-fan'
      : rawTopology === 'triangle-strip' ? 'tri-strip'
      : rawTopology === 'triangle-list' ? 'tri-list'
      : rawTopology === 'line-strip' ? 'line-strip'
      : rawTopology === 'line-list' ? 'line-list'
      : null;
    const topology = ptVsMod ? 'triangle-list'
      : isWireframe ? 'line-list'
      : flatLastMode === 'tri-strip' ? 'triangle-list'
      : flatLastMode === 'line-strip' ? 'line-list'
      : rawTopology;
    const isStrip = topology === 'line-strip' || topology === 'triangle-strip';
    const hiRemap = this.#remapHighBindings([vsCode, fsWgsl]);
    if (hiRemap.remap) {
      if (hiRemap.sources[0] && hiRemap.sources[0] !== vsCode) {
        vsCode = hiRemap.sources[0];
        vsMod = this.#device.createShaderModule({code: vsCode});
      }
      if (hiRemap.sources[1] && hiRemap.sources[1] !== fsWgsl) {
        fsWgsl = hiRemap.sources[1];
        fsMod = this.#device.createShaderModule({code: fsWgsl});
      }
    }
    if (!fsMod && !depthStencil) {
      if (!this.#dummyFsMod) {
        this.#dummyFsMod = this.#device.createShaderModule({code: '@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(0.0); }'});
      }
      fsMod = this.#dummyFsMod;
      if (targets.length === 0) targets.push({format: 'rgba8unorm', writeMask: 0});
    }
    const pipeDesc = {
      layout: 'auto',
      vertex: {
        module: ptVsMod || vsMod,
        entryPoint: desc.vsEntry || 'main',
        buffers: ptVsMod ? safeVBufs.map(vb => (vb ? {...vb, stepMode: 'instance'} : vb)) : safeVBufs,
      },
      ...(fsMod ? {
        fragment: {
          module: fsMod,
          entryPoint: desc.fsEntry || 'main',
          targets,
        },
      } : {}),
      primitive: {
        topology,
        frontFace: desc.frontFace === 1 ? 'cw' : 'ccw',
        cullMode: ptVsMod ? 'none' : (desc.cullMode === 1 ? 'front' : desc.cullMode === 2 ? 'back' : 'none'),
        ...(desc.depthClamp && this.#device.features?.has('depth-clip-control') ? {unclippedDepth: true} : {}),
      },
      multisample: (desc.sampleCount && desc.sampleCount > 1)
        ? {
            count: desc.sampleCount,
            ...(desc.alphaToCoverage && !(fsWgsl && fsWgsl.includes('@builtin(sample_mask)')) ? {alphaToCoverageEnabled: true} : {}),
            ...(desc.sampleMask !== undefined ? {mask: desc.sampleMask} : {}),
          }
        : undefined,
      depthStencil,
    };
    let backFacePipeline = null;
    if (splitStencilBack && pipeDesc.primitive.cullMode === 'none') {
      pipeDesc.primitive.cullMode = 'back';
      backFacePipeline = this.#device.createRenderPipeline({
        ...pipeDesc,
        primitive: {...pipeDesc.primitive, cullMode: 'front'},
        depthStencil: {
          ...depthStencil,
          stencilReadMask: splitStencilBack.readMask,
          stencilWriteMask: splitStencilBack.writeMask,
        },
      });
    }
    const pipeline = this.#device.createRenderPipeline(pipeDesc);
    const usedBindings = new Map(); // "g:b" -> 'uniform' | 'storage' | 'texture' | 'sampler'
    const texDims = new Map(); // "g:b" -> '2d' | '2d-array' | 'cube' | 'cube-array' | '3d'
    const depthTexBindings = new Set();
    const sampledFloatTexBindings = new Set();
    const uintTexBindings = new Set();
    const sintTexBindings = new Set();
    const cmpSampBindings = new Set();
    const arrayLenStorageBindings = new Set();
    const writableStorageBindings = new Set();
    const storageTexBindings = new Set();
    const storageTexFormats = new Map();
    const fsTexVars = new Map(); // "g:b" -> { name, scalar: 'f32'|'u32'|'i32' }
    for (const src of [vsCode || vs.wgsl, fsWgsl]) {
      if (!src) continue;
      for (const m of src.matchAll(/@group\((\d+)\)\s+@binding\((\d+)\)\s+var(?:<([^>]+)>)?\s+(\w+)\s*:\s*([^;]+);/g)) {
        const refs = src.match(new RegExp(`\\b${m[4]}\\b`, 'g'));
        if (!refs || refs.length <= 1) continue; // unreferenced -> omitted by WebGPU layout:'auto'
        const space = (m[3] || '').trim();
        const ty = m[5].trim();
        const kind = ty.startsWith('texture_') ? 'texture' : ty.startsWith('sampler') ? 'sampler' : space.startsWith('uniform') ? 'uniform' : 'storage';
        usedBindings.set(`${m[1]}:${m[2]}`, kind);
        if (kind === 'storage' && space.includes('read_write')) writableStorageBindings.add(`${m[1]}:${m[2]}`);
        if (kind === 'texture') {
          if (ty.startsWith('texture_storage_')) {
            storageTexBindings.add(`${m[1]}:${m[2]}`);
            const fm = ty.match(/<\s*([a-z0-9_]+)\s*,/);
            if (fm) storageTexFormats.set(`${m[1]}:${m[2]}`, fm[1]);
          }
          if (ty.startsWith('texture_depth_')) depthTexBindings.add(`${m[1]}:${m[2]}`);
          if (new RegExp(`textureSample(?:Level|Bias|Grad)?\\(\\s*${m[4]}\\b`).test(src)) sampledFloatTexBindings.add(`${m[1]}:${m[2]}`);
          if (ty.includes('<u32>') || ty.includes('uint,')) uintTexBindings.add(`${m[1]}:${m[2]}`);
          if (ty.includes('<i32>') || ty.includes('sint,')) sintTexBindings.add(`${m[1]}:${m[2]}`);
          const dim = ty.startsWith('texture_cube_array') || ty.startsWith('texture_depth_cube_array') ? 'cube-array'
            : ty.startsWith('texture_cube') || ty.startsWith('texture_depth_cube') ? 'cube'
            : ty.startsWith('texture_2d_array') || ty.startsWith('texture_depth_2d_array') || ty.startsWith('texture_storage_2d_array') ? '2d-array'
            : ty.startsWith('texture_3d') || ty.startsWith('texture_storage_3d') ? '3d' : '2d';
          texDims.set(`${m[1]}:${m[2]}`, dim);
        } else if (kind === 'sampler' && ty.startsWith('sampler_comparison')) {
          cmpSampBindings.add(`${m[1]}:${m[2]}`);
        } else if (kind === 'storage' && new RegExp(`arrayLength\\(\\s*\\(?&\\s*${m[4]}\\b`).test(src)) {
          arrayLenStorageBindings.add(`${m[1]}:${m[2]}`);
        }
        if (src === fsWgsl && kind === 'texture') {
          const sm = ty.match(/<(f32|u32|i32)>/);
          if (sm) fsTexVars.set(`${m[1]}:${m[2]}`, {name: m[4], scalar: sm[1]});
        }
      }
    }
    if (ptVsMod) usedBindings.set('3:31', 'uniform');
    const hasDrawParams = Boolean(vsCode && vsCode.includes('_vmia_draw_params'));
    const fsWritesStorage = Boolean(fsWgsl && fsWgsl.includes('var<storage, read_write>'));
    const vbMeta = safeVBufs.map((vb, vbi) => {
      const orig = (desc.vertexBuffers || [])[vbi];
      return vb ? {stepMode: vb.stepMode, stride: orig?.arrayStride ?? vb.arrayStride ?? 0, divisor: orig?.divisor || 0, attrBaseOffset: attrBaseOffsets[vbi] || 0} : null;
    });
    const hasDivisor = vbMeta.some(v => v && v.divisor > 1);
    const constAlphaColor = Boolean(desc.blendStates && desc.blendStates.some(bs => bs && bs.blendEnable &&
      (bs.srcColorFactor === 12 || bs.srcColorFactor === 13 || bs.dstColorFactor === 12 || bs.dstColorFactor === 13)));
    this.#pipelines.set(id, {
      id, gen: ++this.#pipeGen, pipeline, backFacePipeline, splitStencilBack, kind: 'graphics', usedBindings, texDims, depthTexBindings, sampledFloatTexBindings, uintTexBindings, sintTexBindings, cmpSampBindings, arrayLenStorageBindings, writableStorageBindings, storageTexBindings, storageTexFormats,
      strictBindings: Boolean(vs.fromSpirv || (fs && fs.fromSpirv)),
      isTriangleFan,
      flatLastMode,
      cullAll: (desc.cullMode === 3),
      isWireframe,
      isPointSprite,
      ptExpanded: Boolean(ptVsMod),
      ptVsMod,
      hasDrawParams,
      fsWritesStorage,
      constAlphaColor,
      vbMeta,
      extraVbCopies,
      hasDivisor,
      isStrip, pipeDesc, vsCode, vsEntry: desc.vsEntry || 'main',
      fsCode: fsWgsl || '', fsTexVars, fsOutLocs, bindingRemap: hiRemap.remap,
      variants: new Map(),
    });
    return 0;
  }

  beginRenderPass(colorImgId, depthImgId, clearColor = null, clearDepth = null, extraColors = null, clearStencil = null, rtSub = null) {
    this.endRenderPass();
    if (this.#pendingBlitFlush && this.#activeEnc) {
      this.#device.queue.submit([this.#activeEnc.finish()]);
      this.#activeEnc = null;
      this.#encGen++;
      this.#pendingBlitFlush = false;
    }
    let colorImg = colorImgId ? this.#images.get(colorImgId) : null;
    const depthImg = depthImgId ? this.#images.get(depthImgId) : null;
    if (!colorImg && !depthImg) {
      // Vulkan allows attachmentless render passes (e.g. fragment shaders writing to SSBOs/storage images);
      // WebGPU requires at least one attachment, so bind a dummy rgba8unorm render target.
      const needW = Math.max(256, this.#pendingViewport ? Math.ceil(Math.max(0, this.#pendingViewport.x) + Math.abs(this.#pendingViewport.w)) : 256);
      const needH = Math.max(256, this.#pendingViewport ? Math.ceil(Math.max(0, this.#pendingViewport.y) + Math.abs(this.#pendingViewport.h)) : 256);
      if (!this.#noAttDummyImg || this.#noAttDummyImg.width < needW || this.#noAttDummyImg.height < needH) {
        if (this.#noAttDummyImg?.texture) this.#noAttDummyImg.texture.destroy();
        const tex = this.#device.createTexture({
          size: [needW, needH],
          format: 'rgba8unorm',
          usage: GPUTextureUsage.RENDER_ATTACHMENT,
        });
        this.#noAttDummyImg = {
          id: 0x7FFFFFFD,
          texture: tex,
          view: tex.createView(),
          format: 'rgba8unorm',
          width: needW,
          height: needH,
          mipLevelCount: 1,
          arrayLayers: 1,
          sampleCount: 1,
          is3D: false,
          rtViews: new Map(),
        };
      }
      colorImg = this.#noAttDummyImg;
      clearColor = null;
    }
    const refImg = colorImg || depthImg;
    const c0Mip = rtSub?.c0Mip ?? 0;
    const c0Layer = rtSub?.c0Layer ?? 0;
    const dMip = rtSub?.dMip ?? 0;
    const dLayer = rtSub?.dLayer ?? 0;
    if (colorImg) this.#lastRenderedImgId = colorImgId;
    this.#activePassWidth = Math.max(1, refImg.width >>> c0Mip);
    this.#activePassHeight = Math.max(1, refImg.height >>> c0Mip);
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    const fin = v => (Number.isFinite(v) ? v : 0);
    const safeColor = (c, fmt) => {
      if (!c) return undefined;
      if (fmt && fmt.endsWith('sint') && c.i) return {r: c.i[0], g: c.i[1], b: c.i[2], a: c.i[3]};
      if (fmt && fmt.endsWith('uint') && c.u) return {r: c.u[0], g: c.u[1], b: c.u[2], a: c.u[3]};
      return {r: fin(c.r), g: fin(c.g), b: fin(c.b), a: fin(c.a)};
    };
    // Detect Mesa Zink's 256x256 dummy surfaces used for GL_NONE sparse MRT slots (WebGPU
    // requires all non-null attachments in a render pass to share exact dimensions, and natively
    // supports `null` colorAttachments slots for GL_NONE).
    const rawColors = [];
    if (colorImg) rawColors.push({img: colorImg, mip: c0Mip, layer: c0Layer, clear: clearColor});
    if (extraColors && extraColors.length > 0) {
      for (const ec of extraColors) {
        const img = this.#images.get(ec.imgId);
        if (img) rawColors.push({img, mip: ec.mip || 0, layer: ec.layer || 0, clear: ec.clearColor});
      }
    }
    let targetW = depthImg ? Math.max(1, depthImg.width >>> dMip) : Infinity;
    let targetH = depthImg ? Math.max(1, depthImg.height >>> dMip) : Infinity;
    for (const rc of rawColors) {
      const rw = Math.max(1, rc.img.width >>> rc.mip);
      const rh = Math.max(1, rc.img.height >>> rc.mip);
      if (rw < targetW || (rw === targetW && rh < targetH)) { targetW = rw; targetH = rh; }
    }
    if (!Number.isFinite(targetW)) { targetW = Math.max(1, refImg.width >>> c0Mip); targetH = Math.max(1, refImg.height >>> c0Mip); }
    this.#activePassWidth = targetW;
    this.#activePassHeight = targetH;
    const colorAttachments = [];
    const deferredRgb10Clears = [];
    this.#activeColorFormats = [];
    this.#activeColorRefs = [];
    this.#activeColorImgIds = new Set();
    this.#inputAttachmentCopies = null;
    for (let rci = 0; rci < rawColors.length; ++rci) {
      const rc = rawColors[rci];
      const rw = Math.max(1, rc.img.width >>> rc.mip);
      const rh = Math.max(1, rc.img.height >>> rc.mip);
      if (rw !== targetW || rh !== targetH) {
        colorAttachments.push(null);
        this.#activeColorFormats.push(null);
        this.#activeColorRefs.push(null);
      } else {
        this.#activeColorImgIds.add(rc.img.id);
        let rtFmt = rc.img.format;
        if (rci === 0 && rtSub && rtSub.c0Srgb !== undefined && rtSub.c0Srgb !== null) {
          if (rtSub.c0Srgb === 0 && rtFmt.endsWith('-srgb')) rtFmt = rtFmt.slice(0, -5);
          else if (rtSub.c0Srgb === 1 && (rtFmt === 'rgba8unorm' || rtFmt === 'bgra8unorm')) rtFmt = `${rtFmt}-srgb`;
        }
        // Vulkan MSAA render passes pass 1x resolve targets alongside 4x color attachments;
        // WebGPU requires binding the 1x target as `resolveTarget` on the MSAA colorAttachment.
        if (rci > 0 && (rc.img.sampleCount || 1) === 1 && (rawColors[0].img.sampleCount || 1) > 1) {
          const msaaIdx = colorAttachments.findIndex(a => a && !a.resolveTarget);
          if (msaaIdx >= 0) {
            colorAttachments[msaaIdx].resolveTarget = this.#getRtView(rc.img, rc.mip, rc.layer, rtFmt);
            if (this.#activeColorRefs[msaaIdx]) {
              this.#activeColorRefs[msaaIdx].resolveRef = {img: rc.img, mip: rc.mip, layer: rc.layer, fmt: rtFmt};
            }
            continue;
          }
        }
        colorAttachments.push({
          view: this.#getRtView(rc.img, rc.mip, rc.layer, rtFmt),
          ...(rc.img.is3D ? {depthSlice: Math.min(rc.layer, Math.max(0, ((rc.img.arrayLayers || 1) >>> rc.mip) - 1))} : {}),
          loadOp: rc.clear ? 'clear' : 'load',
          storeOp: 'store',
          clearValue: safeColor(rc.clear, rtFmt),
        });
        if (rtFmt === 'rgb10a2uint' && rc.clear && rc.clear.u &&
            (rc.clear.u[0] > 255 || rc.clear.u[1] > 255 || rc.clear.u[2] > 255)) {
          deferredRgb10Clears.push({attIdx: colorAttachments.length - 1, u: rc.clear.u});
        }
        this.#activeColorFormats.push(rtFmt);
        this.#activeColorRefs.push({img: rc.img, mip: rc.mip, layer: rc.layer, fmt: rtFmt, resolveRef: null});
      }
    }
    const passDesc = {colorAttachments};
    if (!this.#occlusionQuerySet && typeof this.#device.createQuerySet === 'function') {
      try {
        this.#occlusionQuerySet = this.#device.createQuerySet({type: 'occlusion', count: 1024});
        this.#queryResolveBuf = this.#device.createBuffer({
          size: 1024 * 8,
          usage: GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC,
        });
      } catch {}
    }
    if (this.#occlusionQuerySet) passDesc.occlusionQuerySet = this.#occlusionQuerySet;
    this.#activeDepthFormat = depthImg ? depthImg.format : null;
    this.#activeSampleCount = refImg.sampleCount || 1;
    if (depthImg) {
      const hasDepth = depthImg.format.startsWith('depth');
      const hasStencil = depthImg.format.includes('stencil');
      const dClear = (clearDepth !== null && Number.isFinite(clearDepth)) ? Math.max(0, Math.min(1, clearDepth)) : 1.0;
      passDesc.depthStencilAttachment = {
        view: this.#getRtView(depthImg, dMip, dLayer),
        ...(hasDepth ? {
          depthLoadOp: clearDepth !== null ? 'clear' : 'load',
          depthStoreOp: 'store',
          depthClearValue: dClear,
        } : {}),
        ...(hasStencil ? {
          stencilLoadOp: clearStencil !== null ? 'clear' : 'load',
          stencilStoreOp: 'store',
          stencilClearValue: (clearStencil ?? 0) >>> 0,
        } : {}),
      };
    }
    this.#activeDepthImg = depthImg;
    this.#activeDepthRef = depthImg ? {img: depthImg, mip: dMip, layer: dLayer} : null;
    this.#activeRpLoadDesc = {
      colorAttachments: colorAttachments.map(ca => (ca ? {...ca, loadOp: 'load', clearValue: undefined} : null)),
      ...(passDesc.depthStencilAttachment ? {
        depthStencilAttachment: {
          ...passDesc.depthStencilAttachment,
          ...(passDesc.depthStencilAttachment.depthLoadOp ? {depthLoadOp: 'load'} : {}),
          ...(passDesc.depthStencilAttachment.stencilLoadOp ? {stencilLoadOp: 'load'} : {}),
        },
      } : {}),
      ...(passDesc.occlusionQuerySet ? {occlusionQuerySet: passDesc.occlusionQuerySet} : {}),
    };
    this.#activePass = this.#activeEnc.beginRenderPass(passDesc);
    for (const dc of deferredRgb10Clears) {
      // Work around Dawn/Metal loadOp:'clear' clamping rgb10a2uint channels to 255 instead of 1023.
      this.#clearAttachmentsInPass(
        1 | (dc.attIdx << 8),
        dc.u[0] | 0, dc.u[1] | 0, dc.u[2] | 0, dc.u[3] | 0,
        0, 0, this.#activePassWidth, this.#activePassHeight,
      );
    }
    if (this.#pendingViewport) this.#applyViewport(this.#pendingViewport);
    if (this.#pendingScissor) this.#applyScissor(this.#pendingScissor);
    if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
      this.#activePass.setStencilReference(this.#pendingStencilRef);
    }
    if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
      this.#activePass.setBlendConstant(this.#pendingBlendConst);
    }
    return 0;
  }

  #makeYFlipVertexShader(vsCode, entryPoint = 'main', yFlip = true, vpAdj = null, zFlip = false) {
    if (!vsCode) return null;
    const ep = entryPoint.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
    const hdrRe = new RegExp(`@vertex\\s+fn\\s+${ep}\\s*\\(`);
    const hm = hdrRe.exec(vsCode);
    if (!hm) return null;
    // Scan balanced parentheses for parameter list (attributes like @location(0) contain parens).
    const openIdx = hm.index + hm[0].length - 1;
    let depth = 0, closeIdx = -1;
    for (let i = openIdx; i < vsCode.length; ++i) {
      if (vsCode[i] === '(') depth++;
      else if (vsCode[i] === ')') {
        depth--;
        if (depth === 0) { closeIdx = i; break; }
      }
    }
    if (closeIdx < 0) return null;
    const braceIdx = vsCode.indexOf('{', closeIdx + 1);
    if (braceIdx < 0) return null;
    const afterParen = vsCode.slice(closeIdx + 1, braceIdx).trim();
    if (!afterParen.startsWith('->')) return null;
    const retSpec = afterParen.slice(2).trim();
    const origParams = vsCode.slice(openIdx + 1, closeIdx).trim();
    const helperParams = [];
    const argNames = [];
    if (origParams) {
      let d = 0, start = 0;
      const parts = [];
      for (let i = 0; i < origParams.length; ++i) {
        const ch = origParams[i];
        if (ch === '(' || ch === '<') d++;
        else if (ch === ')' || ch === '>') d--;
        else if (ch === ',' && d === 0) { parts.push(origParams.slice(start, i)); start = i + 1; }
      }
      parts.push(origParams.slice(start));
      for (const raw of parts) {
        const p = raw.trim();
        if (!p) continue;
        const stripped = p.replace(/@(?:location|builtin|interpolate)\s*\([^)]*\)\s*/g, '').trim();
        const nm = stripped.match(/^(\w+)\s*:/);
        if (!nm) return null;
        helperParams.push(stripped);
        argNames.push(nm[1]);
      }
    }
    const fmtF = v => {
      const s = Number(v).toPrecision(7);
      return (s.includes('.') || s.includes('e') || s.includes('E')) ? s : `${s}.0`;
    };
    const buildOps = posExpr => {
      let ops = '';
      if (yFlip) ops += ` ${posExpr}.y = -${posExpr}.y;`;
      if (vpAdj) {
        ops += ` ${posExpr}.x = ${posExpr}.x * ${fmtF(vpAdj.sx)} + ${posExpr}.w * ${fmtF(vpAdj.ox)};`;
        ops += ` ${posExpr}.y = ${posExpr}.y * ${fmtF(vpAdj.sy)} + ${posExpr}.w * ${fmtF(vpAdj.oy)};`;
      }
      if (zFlip) ops += ` ${posExpr}.z = ${posExpr}.w - ${posExpr}.z;`;
      return ops;
    };
    let helperRet = retSpec;
    let wrapperBody;
    if (retSpec.includes('@builtin(position)')) {
      helperRet = retSpec.replace(/@builtin\s*\(\s*position\s*\)\s*/g, '').trim();
      wrapperBody = `var _vmia_p = _vmia_orig_${entryPoint}(${argNames.join(', ')});${buildOps('_vmia_p')} return _vmia_p;`;
    } else {
      const structName = retSpec.split(/\s+/)[0];
      const sm = vsCode.match(new RegExp(`struct\\s+${structName}\\s*\\{([^}]*)\\}`));
      if (!sm) return null;
      const pm = sm[1].match(/@builtin\s*\(\s*position\s*\)\s*(\w+)\s*:/);
      if (!pm) return null;
      wrapperBody = `var _vmia_r = _vmia_orig_${entryPoint}(${argNames.join(', ')});${buildOps(`_vmia_r.${pm[1]}`)} return _vmia_r;`;
    }
    return vsCode.slice(0, hm.index)
      + `fn _vmia_orig_${entryPoint}(${helperParams.join(', ')}) -> ${helperRet} {`
      + vsCode.slice(braceIdx + 1)
      + `\n@vertex\nfn ${entryPoint}(${origParams}) -> ${retSpec} {\n    ${wrapperBody}\n}\n`;
  }

  #makeSwizzledFragmentShader(fsCode, swzList) {
    if (!fsCode || !swzList || swzList.length === 0) return null;
    const helpers = [];
    const seenHelper = new Set();
    const byVar = new Map();
    const zeroLit = sc => (sc === 'u32' ? '0u' : sc === 'i32' ? '0i' : '0.0');
    const oneLit = sc => (sc === 'u32' ? '1u' : sc === 'i32' ? '1i' : '1.0');
    const laneExpr = (c, sc) => {
      switch (c) {
        case 1: return zeroLit(sc);
        case 2: return oneLit(sc);
        case 3: return 'v.x';
        case 4: return 'v.y';
        case 5: return 'v.z';
        case 6: return 'v.w';
        default: return 'v.x';
      }
    };
    for (const {name, scalar, swz} of swzList) {
      const fnName = `_vmia_swz_${swz.toString(16).padStart(4, '0')}_${scalar}`;
      byVar.set(name, fnName);
      if (!seenHelper.has(fnName)) {
        seenHelper.add(fnName);
        const c0 = laneExpr(swz & 0xf, scalar);
        const c1 = laneExpr((swz >>> 4) & 0xf, scalar);
        const c2 = laneExpr((swz >>> 8) & 0xf, scalar);
        const c3 = laneExpr((swz >>> 12) & 0xf, scalar);
        helpers.push(`fn ${fnName}(v: vec4<${scalar}>) -> vec4<${scalar}> { return vec4<${scalar}>(${c0}, ${c1}, ${c2}, ${c3}); }`);
      }
    }
    // Wrap textureSample / textureSampleLevel / textureSampleBias / textureSampleGrad / textureLoad
    // calls whose first argument is one of the swizzled texture variables.
    const callRe = /\b(textureSample(?:Level|Bias|Grad)?|textureLoad)\s*\(/g;
    let out = '';
    let last = 0;
    let changed = false;
    let m;
    while ((m = callRe.exec(fsCode)) !== null) {
      const openIdx = m.index + m[0].length - 1;
      let argStart = openIdx + 1;
      while (argStart < fsCode.length && /\s/.test(fsCode[argStart])) argStart++;
      const idMatch = fsCode.slice(argStart).match(/^(\w+)\s*,/);
      if (!idMatch) continue;
      const fnName = byVar.get(idMatch[1]);
      if (!fnName) continue;
      let depth = 0, closeIdx = -1;
      for (let i = openIdx; i < fsCode.length; ++i) {
        if (fsCode[i] === '(') depth++;
        else if (fsCode[i] === ')') {
          depth--;
          if (depth === 0) { closeIdx = i; break; }
        }
      }
      if (closeIdx < 0) continue;
      out += fsCode.slice(last, m.index) + `${fnName}(` + fsCode.slice(m.index, closeIdx + 1) + ')';
      last = closeIdx + 1;
      callRe.lastIndex = closeIdx + 1;
      changed = true;
    }
    if (!changed) return null;
    out += fsCode.slice(last);
    return `${out}\n${helpers.join('\n')}\n`;
  }

  #makePointSpriteVertexShader(vsCode, entryPoint = 'main') {
    if (!vsCode) return null;
    const ep = entryPoint.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
    const hdrRe = new RegExp(`@vertex\\s+fn\\s+${ep}\\s*\\(`);
    const hm = hdrRe.exec(vsCode);
    if (!hm) return null;
    const openIdx = hm.index + hm[0].length - 1;
    let depth = 0, closeIdx = -1;
    for (let i = openIdx; i < vsCode.length; ++i) {
      if (vsCode[i] === '(') depth++;
      else if (vsCode[i] === ')') {
        depth--;
        if (depth === 0) { closeIdx = i; break; }
      }
    }
    if (closeIdx < 0) return null;
    const braceIdx = vsCode.indexOf('{', closeIdx + 1);
    if (braceIdx < 0) return null;
    const afterParen = vsCode.slice(closeIdx + 1, braceIdx).trim();
    if (!afterParen.startsWith('->')) return null;
    const retSpec = afterParen.slice(2).trim();
    const origParams = vsCode.slice(openIdx + 1, closeIdx).trim();
    const helperParams = [];
    const wrapperParams = ['@builtin(vertex_index) _vmia_qi: u32', '@builtin(instance_index) _vmia_pi: u32'];
    const callArgs = [];
    if (origParams) {
      let d = 0, start = 0;
      const parts = [];
      for (let i = 0; i < origParams.length; ++i) {
        const ch = origParams[i];
        if (ch === '(' || ch === '<') d++;
        else if (ch === ')' || ch === '>') d--;
        else if (ch === ',' && d === 0) { parts.push(origParams.slice(start, i)); start = i + 1; }
      }
      parts.push(origParams.slice(start));
      for (const raw of parts) {
        const p = raw.trim();
        if (!p) continue;
        const stripped = p.replace(/@(?:location|builtin|interpolate)\s*\([^)]*\)\s*/g, '').trim();
        const nm = stripped.match(/^(\w+)\s*:/);
        if (!nm) return null;
        helperParams.push(stripped);
        if (p.includes('@builtin(vertex_index)')) {
          callArgs.push('((_vmia_pi % max(1u, _vmia_pt_vp.draw.z)) + _vmia_pt_vp.draw.y)');
        } else if (p.includes('@builtin(instance_index)')) {
          callArgs.push('((_vmia_pi / max(1u, _vmia_pt_vp.draw.z)) + _vmia_pt_vp.draw.x)');
        } else {
          wrapperParams.push(p);
          callArgs.push(nm[1]);
        }
      }
    }
    const quadSetup =
      `    var _vmia_q = array<vec2<f32>, 6>(vec2<f32>(-1.0, -1.0), vec2<f32>(1.0, -1.0), vec2<f32>(1.0, 1.0), vec2<f32>(-1.0, -1.0), vec2<f32>(1.0, 1.0), vec2<f32>(-1.0, 1.0));\n` +
      `    let _vmia_c = _vmia_q[_vmia_qi % 6u];\n` +
      `    let _vmia_pc = vec2<f32>(_vmia_c.x * 0.5 + 0.5, 0.5 - _vmia_c.y * 0.5);\n`;
    let extraStruct = '';
    let wrapRet = '_VmiaPtOut';
    let helperRet = retSpec;
    let body = '';
    if (retSpec.includes('@builtin(position)')) {
      helperRet = retSpec.replace(/@builtin\s*\(\s*position\s*\)\s*/g, '').trim();
      extraStruct = `struct _VmiaPtOut { @builtin(position) pos: vec4<f32>, @location(15) pc: vec2<f32>, }\n`;
      body = quadSetup +
        `    var _p = _vmia_pt_orig_${entryPoint}(${callArgs.join(', ')});\n` +
        `    if (_vmia_pt_vp.vp.z < 0.0) { _p.y = -_p.y; }\n` +
        `    _p.x = _p.x + _vmia_c.x * (1.0 / max(1.0, _vmia_pt_vp.vp.x)) * _p.w;\n` +
        `    _p.y = _p.y + _vmia_c.y * (1.0 / max(1.0, _vmia_pt_vp.vp.y)) * _p.w;\n` +
        `    return _VmiaPtOut(_p, _vmia_pc);\n`;
    } else {
      const structName = retSpec.split(/\s+/)[0];
      const sm = vsCode.match(new RegExp(`struct\\s+${structName}\\s*\\{([^}]*)\\}`));
      if (!sm) return null;
      const fields = sm[1].split(',').map(s => s.trim()).filter(Boolean);
      const pm = sm[1].match(/@builtin\s*\(\s*position\s*\)\s*(\w+)\s*:/);
      if (!pm) return null;
      const posField = pm[1];
      const psMatch = sm[1].match(/@location\s*\(\s*14\s*\)[^:]*\b(\w+)\s*:/);
      const psExpr = psMatch ? `max(1.0, _r.${psMatch[1]})` : '1.0';
      const hasLoc15 = /@location\s*\(\s*15\s*\)/.test(sm[1]);
      const fieldNames = [];
      for (const f of fields) {
        const fnm = f.match(/(\w+)\s*:/);
        if (fnm) fieldNames.push(fnm[1]);
      }
      extraStruct = `struct _VmiaPtOut {\n    ${fields.join(',\n    ')}${hasLoc15 ? '' : ',\n    @location(15) _vmia_pc_out: vec2<f32>'}\n}\n`;
      body = quadSetup +
        `    var _r = _vmia_pt_orig_${entryPoint}(${callArgs.join(', ')});\n` +
        `    if (_vmia_pt_vp.vp.z < 0.0) { _r.${posField}.y = -_r.${posField}.y; }\n` +
        `    let _ps = ${psExpr};\n` +
        `    _r.${posField}.x = _r.${posField}.x + _vmia_c.x * (_ps / max(1.0, _vmia_pt_vp.vp.x)) * _r.${posField}.w;\n` +
        `    _r.${posField}.y = _r.${posField}.y + _vmia_c.y * (_ps / max(1.0, _vmia_pt_vp.vp.y)) * _r.${posField}.w;\n` +
        `    return _VmiaPtOut(${fieldNames.map(n => `_r.${n}`).join(', ')}${hasLoc15 ? '' : ', _vmia_pc'});\n`;
    }
    return vsCode.slice(0, hm.index)
      + `fn _vmia_pt_orig_${entryPoint}(${helperParams.join(', ')}) -> ${helperRet} {`
      + vsCode.slice(braceIdx + 1)
      + `\nstruct _VmiaPtVp { vp: vec4<f32>, draw: vec4<u32>, }\n@group(3) @binding(31) var<uniform> _vmia_pt_vp: _VmiaPtVp;\n`
      + extraStruct
      + `@vertex\nfn ${entryPoint}(${wrapperParams.join(', ')}) -> ${wrapRet} {\n${body}}\n`;
  }

  #resolveGraphicsPipeline(p, indexFormat = null, bindings = null, vertexBufIds = null) {
    const needStrip = Boolean(p.isStrip && indexFormat);
    const needPt = Boolean(p.isPointSprite);
    const needFlip = Boolean(!needPt && this.#viewportYFlip && p.strictBindings && p.vsCode);
    const vpAdj = (!needPt && p.strictBindings && p.vsCode) ? this.#viewportClipAdj : null;
    const zFlip = Boolean(!needPt && this.#viewportZFlip && p.strictBindings && p.vsCode);
    const vpKey = (vpAdj ? `${vpAdj.sx.toFixed(4)},${vpAdj.ox.toFixed(4)},${vpAdj.sy.toFixed(4)},${vpAdj.oy.toFixed(4)}` : '') + (zFlip ? ':zf' : '');
    const needWindingFlip = Boolean(!needPt && this.#viewportNegH && p.strictBindings);
    const db = (this.#dynamicDepthBias && p.pipeDesc.depthStencil) ? this.#dynamicDepthBias : null;
    const dbKey = db ? `${Math.round(db.c)}:${db.s}` : '';
    const hasSparseNull = this.#activeColorFormats.some(f => f === null);
    const sparseKey = hasSparseNull ? this.#activeColorFormats.map(f => (f ? '1' : '0')).join('') : '';
    // Check whether active render pass attachments (color count/formats, depth format, sampleCount)
    // differ from the pipeline's compiled descriptor (e.g. sRGB/linear view, depth-only pass,
    // no-depth pass, MSAA mismatch, or different attachment format).
    let attMismatch = false;
    const origTargets = p.pipeDesc.fragment?.targets || [];
    if (origTargets.length !== this.#activeColorFormats.length) {
      attMismatch = true;
    } else {
      for (let i = 0; i < this.#activeColorFormats.length; ++i) {
        const af = this.#activeColorFormats[i];
        const pf = origTargets[i]?.format ?? null;
        if (af !== pf) { attMismatch = true; break; }
      }
    }
    const pipeDepthFmt = p.pipeDesc.depthStencil?.format ?? null;
    if (pipeDepthFmt !== this.#activeDepthFormat) attMismatch = true;
    const pipeSamples = p.pipeDesc.multisample?.count ?? 1;
    if (pipeSamples !== this.#activeSampleCount) attMismatch = true;
    const attKey = attMismatch
      ? `${this.#activeColorFormats.map(f => f || '_').join(',')}|${this.#activeDepthFormat || '_'}|${this.#activeSampleCount}`
      : '';
    let swzKey = '';
    let swzList = null;
    if (p.fsTexVars && p.fsTexVars.size > 0 && bindings && bindings.length > 0) {
      for (let i = 0; i < bindings.length; ++i) {
        const b = bindings[i];
        const rawB = b.binding >>> 0;
        if ((rawB & 0x80000000) === 0) continue;
        const swz = Math.floor(Number(b.offset || 0) / 0x100000000) & 0xffff;
        if (!swz) continue;
        const g = (b.group ?? ((rawB >>> 16) & 0x7fff)) >>> 0;
        const slot = rawB & 0xffff;
        const tv = p.fsTexVars.get(`${g}:${slot}`);
        if (!tv) continue;
        if (!swzList) swzList = [];
        swzList.push({key: `${g}:${slot}=${swz.toString(16)}`, name: tv.name, scalar: tv.scalar, swz});
      }
      if (swzList) {
        if (swzList.length > 1) swzList.sort((a, b) => (a.key < b.key ? -1 : a.key > b.key ? 1 : 0));
        swzKey = swzList.map(x => x.key).join(',');
      }
    }
    const isOrigTriTopo = !needPt && (
      p.pipeDesc.primitive?.topology === 'triangle-list' ||
      p.pipeDesc.primitive?.topology === 'triangle-strip'
    );
    const needSplitStencilRef = Boolean(
      isOrigTriTopo &&
      !p.splitStencilBack &&
      p.pipeDesc.depthStencil &&
      p.pipeDesc.primitive?.cullMode === 'none' &&
      this.#pendingStencilRef !== null &&
      this.#pendingStencilRefFront !== this.#pendingStencilRefBack,
    );
    if (!needStrip && !needPt && !needFlip && !vpKey && !needWindingFlip && !dbKey && !swzKey && !sparseKey && !attKey && !needSplitStencilRef) return p;
    const key = `${needStrip ? indexFormat : ''}:${needPt ? 'pt' : ''}:${needFlip ? 1 : 0}:${vpKey}:${needWindingFlip ? 1 : 0}:${dbKey}:${swzKey}:${sparseKey}:${attKey}:${needSplitStencilRef ? 'sr' : ''}`;
    let variant = p.variants.get(key);
    if (variant) return variant;
    let vertex = p.pipeDesc.vertex;
    let primitive = needStrip ? {...p.pipeDesc.primitive, stripIndexFormat: indexFormat} : p.pipeDesc.primitive;
    let usedBindings = p.usedBindings;
    if (needPt) {
      if (!p.ptVsMod) {
        const ptCode = this.#makePointSpriteVertexShader(p.vsCode, p.vsEntry);
        p.ptVsMod = ptCode ? this.#device.createShaderModule({code: ptCode}) : null;
      }
      if (p.ptVsMod) {
        const instBufs = (vertex.buffers || []).map((vb, idx) => {
          if (!vb) return vb;
          const origMeta = p.vbMeta?.[idx];
          if (origMeta && origMeta.stepMode === 'instance') {
            return {...vb, stepMode: 'vertex', arrayStride: 0};
          }
          return {...vb, stepMode: 'instance'};
        });
        vertex = {...vertex, module: p.ptVsMod, buffers: instBufs};
        primitive = {...primitive, topology: 'triangle-list', cullMode: 'none'};
        usedBindings = new Map(p.usedBindings);
        usedBindings.set('3:31', 'uniform');
      }
    } else if (needFlip || vpAdj || zFlip) {
      if (needFlip && !vpAdj && !zFlip) {
        if (!p.yFlipVsMod) {
          const flippedCode = this.#makeYFlipVertexShader(p.vsCode, p.vsEntry, true, null, false);
          p.yFlipVsMod = flippedCode ? this.#device.createShaderModule({code: flippedCode}) : p.pipeDesc.vertex.module;
        }
        vertex = {...vertex, module: p.yFlipVsMod};
      } else {
        const adjCode = this.#makeYFlipVertexShader(p.vsCode, p.vsEntry, needFlip, vpAdj, zFlip);
        if (adjCode) vertex = {...vertex, module: this.#device.createShaderModule({code: adjCode})};
      }
    }
    let fragment = p.pipeDesc.fragment;
    if (swzKey) {
      const patchedFs = this.#makeSwizzledFragmentShader(p.fsCode, swzList);
      if (patchedFs) {
        fragment = {...fragment, module: this.#device.createShaderModule({code: patchedFs})};
      }
    }
    if (needWindingFlip) {
      const ff = primitive.frontFace === 'cw' ? 'ccw' : 'cw';
      primitive = {...primitive, frontFace: ff};
    }
    const isTriTopo = primitive.topology === 'triangle-list' || primitive.topology === 'triangle-strip';
    let depthStencil = p.pipeDesc.depthStencil;
    if (db && isTriTopo) {
      depthStencil = {
        ...depthStencil,
        depthBias: Math.round(db.c),
        depthBiasSlopeScale: db.s,
        ...(db.clamp ? {depthBiasClamp: db.clamp} : {}),
      };
    } else if (!isTriTopo && depthStencil && (depthStencil.depthBias || depthStencil.depthBiasSlopeScale || depthStencil.depthBiasClamp)) {
      depthStencil = {...depthStencil};
      delete depthStencil.depthBias;
      delete depthStencil.depthBiasSlopeScale;
      delete depthStencil.depthBiasClamp;
    }
    if (attKey) {
      if (fragment) {
        const baseTargets = Array.isArray(fragment.targets) ? fragment.targets : [];
        const newTargets = this.#activeColorFormats.map((af, i) => {
          if (!af) return null;
          const prev = baseTargets[i] || baseTargets[0] || {};
          const nonBlendable = af.endsWith('uint') || af.endsWith('sint') || af.endsWith('32float');
          const t = {...prev, format: af};
          if (nonBlendable) delete t.blend;
          if (p.fsCode && (!p.fsOutLocs || !p.fsOutLocs.has(i))) {
            t.writeMask = 0;
            delete t.blend;
          }
          return t;
        });
        fragment = {...fragment, targets: newTargets};
      }
      const isStencilOnly = this.#activeDepthFormat === 'stencil8' || Boolean(this.#activeDepthImg?.isStencilOnly);
      if (!this.#activeDepthFormat) {
        depthStencil = undefined;
      } else if (!depthStencil) {
        depthStencil = {format: this.#activeDepthFormat, depthWriteEnabled: false, depthCompare: 'always'};
      } else if (depthStencil.format !== this.#activeDepthFormat || isStencilOnly) {
        depthStencil = {
          ...depthStencil,
          format: this.#activeDepthFormat,
          ...(isStencilOnly ? {depthWriteEnabled: false, depthCompare: 'always'} : {}),
        };
      }
    } else if (sparseKey && fragment && Array.isArray(fragment.targets)) {
      fragment = {
        ...fragment,
        targets: fragment.targets.map((t, i) => (this.#activeColorFormats[i] === null ? null : t)),
      };
    }
    const multisample = attKey
      ? {...(p.pipeDesc.multisample || {}), count: this.#activeSampleCount}
      : p.pipeDesc.multisample;
    if (needSplitStencilRef) {
      primitive = {...primitive, cullMode: 'back'};
    }
    const activePipe = this.#device.createRenderPipeline({...p.pipeDesc, vertex, fragment, primitive, depthStencil, ...(multisample ? {multisample} : {})});
    const activeBackPipe = (p.splitStencilBack || needSplitStencilRef)
      ? this.#device.createRenderPipeline({
          ...p.pipeDesc,
          vertex,
          fragment,
          primitive: {...primitive, cullMode: 'front'},
          ...(multisample ? {multisample} : {}),
          depthStencil: p.splitStencilBack
            ? {
                ...depthStencil,
                stencilReadMask: p.splitStencilBack.readMask,
                stencilWriteMask: p.splitStencilBack.writeMask,
              }
            : depthStencil,
        })
      : null;
    variant = {...p, id: `${p.id}:${key}`, gen: ++this.#pipeGen, pipeline: activePipe, backFacePipeline: activeBackPipe, usedBindings, ptExpanded: Boolean(needPt && p.ptVsMod)};
    p.variants.set(key, variant);
    return variant;
  }

  #applyViewport(vp) {
    // Vulkan NDC is Y-down (y=-1 top) while WebGPU NDC is Y-up (y=+1 top).
    // Positive Vulkan viewport height therefore needs a clip-space Y flip on WebGPU,
    // whereas VK_KHR_maintenance1 negative height (vp.h < 0) cancels the flip out.
    this.#viewportYFlip = !(vp && vp.h < 0);
    this.#viewportNegH = Boolean(vp && vp.h < 0);
    this.#viewportZFlip = false;
    this.#viewportClipAdj = null;
    if (!this.#activePass || !this.#activePassWidth || !this.#activePassHeight) return;
    let {x, y, w, h, minD, maxD} = vp;
    if (h < 0) { y += h; h = -h; }
    if (w < 0) { x += w; w = -w; }
    const pw = this.#activePassWidth;
    const ph = this.#activePassHeight;
    const cx = Math.max(0, Math.min(x, pw));
    const cy = Math.max(0, Math.min(y, ph));
    const cx1 = Math.max(cx, Math.min(x + w, pw));
    const cy1 = Math.max(cy, Math.min(y + h, ph));
    const cw = cx1 - cx;
    const ch = cy1 - cy;
    minD = Math.max(0, Math.min(1, minD));
    maxD = Math.max(0, Math.min(1, maxD));
    if (minD > maxD) {
      this.#viewportZFlip = true;
      const tmp = minD; minD = maxD; maxD = tmp;
    }
    if (cw > 0 && ch > 0 && (cx !== x || cy !== y || cw !== w || ch !== h)) {
      this.#viewportClipAdj = {
        sx: w / cw,
        ox: (2 * (x - cx) + w - cw) / cw,
        sy: h / ch,
        oy: -(2 * (y - cy) + h - ch) / ch,
      };
    }
    if (cw > 0 && ch > 0 && typeof this.#activePass.setViewport === 'function') {
      this.#activePass.setViewport(cx, cy, cw, ch, minD, maxD);
    }
  }

  #applyScissor(sc) {
    if (!this.#activePass || !this.#activePassWidth || !this.#activePassHeight) return;
    const x0 = Math.max(0, Math.min(sc.x | 0, this.#activePassWidth));
    const y0 = Math.max(0, Math.min(sc.y | 0, this.#activePassHeight));
    const x1 = Math.max(x0, Math.min((sc.x | 0) + (sc.w >>> 0), this.#activePassWidth));
    const y1 = Math.max(y0, Math.min((sc.y | 0) + (sc.h >>> 0), this.#activePassHeight));
    if (typeof this.#activePass.setScissorRect === 'function') {
      this.#activePass.setScissorRect(x0, y0, x1 - x0, y1 - y0);
    }
  }

  setViewport(x, y, w, h, minD = 0, maxD = 1) {
    this.#pendingViewport = {x, y, w, h, minD, maxD};
    this.#viewportYFlip = !(h < 0);
    this.#viewportNegH = h < 0;
    if (this.#activePass) this.#applyViewport(this.#pendingViewport);
  }

  setScissor(x, y, w, h) {
    this.#pendingScissor = {x, y, w, h};
    if (this.#activePass) this.#applyScissor(this.#pendingScissor);
  }

  #ensureOccQueryActive() {
    if (this.#pendingOccQuerySlot >= 0 && !this.#occQueryActive && this.#activePass && this.#occlusionQuerySet && typeof this.#activePass.beginOcclusionQuery === 'function') {
      const qIdx = this.#pendingOccQuerySlot;
      if (!this.#usedOccQueries.has(qIdx)) {
        this.#usedOccQueries.add(qIdx);
        this.#activePass.beginOcclusionQuery(qIdx);
        this.#occQueryActive = true;
      }
    }
  }

  setStencilRef(ref) {
    const r = ref >>> 0;
    if (r & 0x80000000) {
      if (this.#activePass && this.#occlusionQuerySet && this.#occQueryActive && typeof this.#activePass.endOcclusionQuery === 'function') {
        this.#activePass.endOcclusionQuery();
        this.#occQueryActive = false;
      }
      this.#pendingOccQuerySlot = r & 1023;
      return;
    }
    if (r & 0x40000000) {
      if (this.#activePass && this.#occlusionQuerySet && typeof this.#activePass.endOcclusionQuery === 'function') {
        if (!this.#occQueryActive && this.#pendingOccQuerySlot >= 0 && typeof this.#activePass.beginOcclusionQuery === 'function') {
          // Empty query (no draws inside begin/end): emit an empty begin+end so GPUQuerySet writes 0.
          const qIdx = this.#pendingOccQuerySlot;
          if (!this.#usedOccQueries.has(qIdx)) {
            this.#usedOccQueries.add(qIdx);
            this.#activePass.beginOcclusionQuery(qIdx);
            this.#activePass.endOcclusionQuery();
          }
        } else if (this.#occQueryActive) {
          this.#activePass.endOcclusionQuery();
          this.#occQueryActive = false;
        }
      }
      this.#pendingOccQuerySlot = -1;
      return;
    }
    const sv = r & 0xFF;
    const face = (r >>> 8) & 3;
    if (face === 0 || (face & 1)) this.#pendingStencilRefFront = sv;
    if (face === 0 || (face & 2)) this.#pendingStencilRefBack = sv;
    this.#pendingStencilRef = this.#pendingStencilRefFront;
    if (this.#activePass && typeof this.#activePass.setStencilReference === 'function') {
      this.#activePass.setStencilReference(this.#pendingStencilRefFront);
    }
  }

  setBlendConstants(r, g, b, a) {
    this.#pendingBlendConst = {r, g, b, a};
    if (this.#activePass && typeof this.#activePass.setBlendConstant === 'function') {
      this.#activePass.setBlendConstant(this.#pendingBlendConst);
    }
  }

  setDepthBias(c, clamp, s) {
    if (c === 0 && s === 0) {
      this.#dynamicDepthBias = null;
    } else {
      this.#dynamicDepthBias = {c, clamp, s};
    }
  }

  #getBlitPipeline(format, is3D = false) {
    const key = is3D ? `${format}:3d` : format;
    let p = this.#blitPipelines.get(key);
    if (p) return p;
    const isIntFmt = format.endsWith('uint') || format.endsWith('sint') || format === 'stencil8';
    const sc = format.endsWith('sint') ? 'i32' : 'u32';
    const code = is3D ? (isIntFmt ? `
      struct BlitRect { uv: vec4<f32>, zslice: vec4<f32> };
      @group(0) @binding(0) var<uniform> rect: BlitRect;
      @group(0) @binding(1) var srcTex: texture_3d<${sc}>;
      struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
      @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
        var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
        var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
        var o: VSOut;
        o.pos = vec4(p[vid], 0.0, 1.0);
        o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
        return o;
      }
      @fragment fn fs(in: VSOut) -> @location(0) vec4<${sc}> {
        let dims = vec3<f32>(textureDimensions(srcTex, 0));
        let xyz = vec3<i32>(clamp(vec3<f32>(in.uv, rect.zslice.x), vec3<f32>(0.0), vec3<f32>(0.999999)) * dims);
        return textureLoad(srcTex, xyz, 0);
      }
    ` : `
      struct BlitRect { uv: vec4<f32>, zslice: vec4<f32> };
      @group(0) @binding(0) var<uniform> rect: BlitRect;
      @group(0) @binding(1) var srcTex: texture_3d<f32>;
      @group(0) @binding(2) var srcSamp: sampler;
      struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
      @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
        var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
        var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
        var o: VSOut;
        o.pos = vec4(p[vid], 0.0, 1.0);
        o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
        return o;
      }
      @fragment fn fs(in: VSOut) -> @location(0) vec4<f32> {
        return textureSampleLevel(srcTex, srcSamp, vec3<f32>(in.uv, rect.zslice.x), 0.0);
      }
    `) : isIntFmt ? `
      struct BlitRect { uv: vec4<f32> };
      @group(0) @binding(0) var<uniform> rect: BlitRect;
      @group(0) @binding(1) var srcTex: texture_2d<${sc}>;
      struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
      @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
        var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
        var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
        var o: VSOut;
        o.pos = vec4(p[vid], 0.0, 1.0);
        o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
        return o;
      }
      @fragment fn fs(in: VSOut) -> @location(0) vec4<${sc}> {
        let dims = vec2<f32>(textureDimensions(srcTex, 0));
        let xy = vec2<i32>(clamp(in.uv, vec2<f32>(0.0), vec2<f32>(0.999999)) * dims);
        return textureLoad(srcTex, xy, 0);
      }
    ` : `
      struct BlitRect { uv: vec4<f32> };
      @group(0) @binding(0) var<uniform> rect: BlitRect;
      @group(0) @binding(1) var srcTex: texture_2d<f32>;
      @group(0) @binding(2) var srcSamp: sampler;
      struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
      @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
        var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
        var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
        var o: VSOut;
        o.pos = vec4(p[vid], 0.0, 1.0);
        o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
        return o;
      }
      @fragment fn fs(in: VSOut) -> @location(0) vec4<f32> {
        return textureSample(srcTex, srcSamp, in.uv);
      }
    `;
    const mod = this.#device.createShaderModule({code});
    p = this.#device.createRenderPipeline({
      layout: 'auto',
      vertex: {module: mod, entryPoint: 'vs'},
      fragment: {module: mod, entryPoint: 'fs', targets: [{format}]},
      primitive: {topology: 'triangle-list'},
    });
    this.#blitPipelines.set(key, p);
    return p;
  }

  #clearAttachmentsInPass(aspectAndAtt, cv0, cv1, cv2, cv3, rx, ry, rw, rh, layerPack = 0x00010000) {
    if (!this.#activePass || rw <= 0 || rh <= 0) return 0;
    const baseL = layerPack & 0xFFFF;
    const lcnt = Math.max(1, (layerPack >>> 16) & 0xFFFF);
    const aspect = aspectAndAtt & 0xFF;
    const catt = (aspectAndAtt >>> 8) & 0xFF;
    const clearColor = (aspect & 1) !== 0;
    const clearDepth = (aspect & 2) !== 0;
    const clearStencil = (aspect & 4) !== 0 && Boolean(this.#activeDepthFormat && this.#activeDepthFormat.includes('stencil'));
    if (!clearColor && !clearDepth && !clearStencil) return 0;
    const f32 = new Float32Array(4);
    const i32 = new Int32Array(f32.buffer);
    i32[0] = cv0 | 0; i32[1] = cv1 | 0; i32[2] = cv2 | 0; i32[3] = cv3 | 0;
    const key = `${this.#activeColorFormats.join(',')}|${this.#activeDepthFormat || ''}|${this.#activeSampleCount}|${clearColor ? catt : -1}|${clearDepth ? 1 : 0}|${clearStencil ? 1 : 0}`;
    let pipe = this.#clearAttPipelines.get(key);
    if (!pipe) {
      const nCol = this.#activeColorFormats.length;
      const targets = this.#activeColorFormats.map((fmt, idx) => ({
        format: fmt,
        writeMask: (clearColor && idx === catt) ? GPUColorWrite.ALL : 0,
      }));
      const targetIdx = clearColor ? Math.min(catt, Math.max(0, nCol - 1)) : 0;
      const targetFmt = nCol > 0 ? (this.#activeColorFormats[targetIdx] || '') : '';
      const isUint = targetFmt.endsWith('uint');
      const isSint = targetFmt.endsWith('sint');
      const colTy = isUint ? 'vec4<u32>' : isSint ? 'vec4<i32>' : 'vec4<f32>';
      const retDecl = nCol > 0 ? `@location(${targetIdx}) ${colTy}` : '';
      const wgsl = `
        struct Ubo { col: ${colTy}, depth: f32 };
        @group(0) @binding(0) var<uniform> u: Ubo;
        @vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
          var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
          return vec4<f32>(p[vi], u.depth, 1.0);
        }
        @fragment fn fs() ${retDecl ? `-> ${retDecl}` : ''} { ${retDecl ? 'return u.col;' : ''} }
      `;
      const mod = this.#device.createShaderModule({code: wgsl});
      const pd = {
        layout: 'auto',
        vertex: {module: mod, entryPoint: 'vs'},
        fragment: {module: mod, entryPoint: 'fs', targets},
        primitive: {topology: 'triangle-list', cullMode: 'none'},
      };
      if (this.#activeSampleCount > 1) pd.multisample = {count: this.#activeSampleCount};
      if (this.#activeDepthFormat) {
        pd.depthStencil = {
          format: this.#activeDepthFormat,
          depthWriteEnabled: clearDepth,
          depthCompare: 'always',
          ...(clearStencil ? {
            stencilFront: {compare: 'always', failOp: 'replace', depthFailOp: 'replace', passOp: 'replace'},
            stencilBack:  {compare: 'always', failOp: 'replace', depthFailOp: 'replace', passOp: 'replace'},
            stencilReadMask: 0xFF,
            stencilWriteMask: 0xFF,
          } : {}),
        };
      }
      pipe = this.#device.createRenderPipeline(pd);
      this.#clearAttPipelines.set(key, pipe);
    }
    if (!this.#clearAttUbo) {
      this.#clearAttUbo = this.#device.createBuffer({
        size: 65536,
        usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
      });
      this.#clearAttUboOff = 0;
    }
    const uboOff = this.#clearAttUboOff;
    this.#clearAttUboOff = (this.#clearAttUboOff + 256) & 0xFF00;
    const uboBuf = new ArrayBuffer(32);
    const uboU32 = new Uint32Array(uboBuf);
    const uboF32 = new Float32Array(uboBuf);
    uboU32[0] = cv0 >>> 0; uboU32[1] = cv1 >>> 0; uboU32[2] = cv2 >>> 0; uboU32[3] = cv3 >>> 0;
    uboF32[4] = clearDepth ? f32[0] : 0.0;
    this.#device.queue.writeBuffer(this.#clearAttUbo, uboOff, uboBuf);
    const bg = this.#device.createBindGroup({
      layout: pipe.getBindGroupLayout(0),
      entries: [{binding: 0, resource: {buffer: this.#clearAttUbo, offset: uboOff, size: 32}}],
    });
    const pw = this.#activePassWidth || 1, ph = this.#activePassHeight || 1;
    const sx = Math.max(0, Math.min(pw, rx | 0));
    const sy = Math.max(0, Math.min(ph, ry | 0));
    const sw = Math.max(0, Math.min(pw - sx, rw | 0));
    const sh = Math.max(0, Math.min(ph - sy, rh | 0));
    if (sw > 0 && sh > 0) {
      if (this.#occQueryActive && typeof this.#activePass.endOcclusionQuery === 'function') {
        // Vulkan spec: vkCmdClearAttachments does not contribute to occlusion queries.
        this.#activePass.endOcclusionQuery();
        this.#occQueryActive = false;
      }
      const drawClearOnPass = pass => {
        pass.setViewport(0, 0, pw, ph, 0, 1);
        pass.setScissorRect(sx, sy, sw, sh);
        pass.setPipeline(pipe);
        pass.setBindGroup(0, bg);
        if (clearStencil && typeof pass.setStencilReference === 'function') {
          pass.setStencilReference((cv1 >>> 0) & 0xFF);
        }
        pass.draw(3, 1, 0, 0);
      };
      if (baseL === 0 && lcnt === 1) {
        drawClearOnPass(this.#activePass);
      } else if (this.#activeEnc && this.#activeRpLoadDesc) {
        // Multi-layer / non-zero baseArrayLayer vkCmdClearAttachments: temporarily end the active
        // render pass, clear each requested array layer [baseL .. baseL + lcnt - 1], then resume.
        this.#activePass.end();
        this.#activePass = null;
        for (let li = 0; li < lcnt; ++li) {
          const layOff = baseL + li;
          const layerColors = this.#activeColorRefs.map(ref => {
            if (!ref) return null;
            const maxL = Math.max(1, ref.img.arrayLayers || 1);
            const targetL = Math.min(ref.layer + layOff, maxL - 1);
            const att = {
              view: this.#getRtView(ref.img, ref.mip, targetL, ref.fmt),
              ...(ref.img.is3D ? {depthSlice: targetL} : {}),
              loadOp: 'load',
              storeOp: 'store',
            };
            if (ref.resolveRef) {
              const rMaxL = Math.max(1, ref.resolveRef.img.arrayLayers || 1);
              const rTargetL = Math.min(ref.resolveRef.layer + layOff, rMaxL - 1);
              att.resolveTarget = this.#getRtView(ref.resolveRef.img, ref.resolveRef.mip, rTargetL, ref.resolveRef.fmt);
            }
            return att;
          });
          const layerDesc = {colorAttachments: layerColors};
          if (this.#activeDepthRef && this.#activeRpLoadDesc.depthStencilAttachment) {
            const dr = this.#activeDepthRef;
            const dMaxL = Math.max(1, dr.img.arrayLayers || 1);
            const dTargetL = Math.min(dr.layer + layOff, dMaxL - 1);
            layerDesc.depthStencilAttachment = {
              ...this.#activeRpLoadDesc.depthStencilAttachment,
              view: this.#getRtView(dr.img, dr.mip, dTargetL),
            };
          }
          const lp = this.#activeEnc.beginRenderPass(layerDesc);
          drawClearOnPass(lp);
          lp.end();
        }
        this.#activePass = this.#activeEnc.beginRenderPass(this.#activeRpLoadDesc);
        if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
          this.#activePass.setBlendConstant(this.#pendingBlendConst);
        }
      } else {
        drawClearOnPass(this.#activePass);
      }
      this.#passPipeline = null;
      this.#passBindGroups.length = 0;
      if (clearStencil && this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
        this.#activePass.setStencilReference(this.#pendingStencilRef);
      }
      if (this.#pendingViewport) this.#applyViewport(this.#pendingViewport);
      if (this.#pendingScissor) this.#applyScissor(this.#pendingScissor);
      else this.#activePass.setScissorRect(0, 0, pw, ph);
    }
    return 0;
  }

  blitImage(srcId, dstId, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, filter = 1) {
    if (srcId === 0xFFFFFFFE) {
      return this.#clearAttachmentsInPass(dstId, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, filter);
    }
    const src = this.#images.get(srcId), dst = this.#images.get(dstId);
    if (!src || !dst) return -22;
    const is3dSlice = ((filter & (1 << 20)) !== 0) && src.is3D && dst.is3D;
    const filt = is3dSlice ? (filter & 1) : (filter & 0xFF);
    const srcMip = Math.min((filter >>> 8) & (is3dSlice ? 0xF : 0xFF), Math.max(0, (src.mipLevelCount || 1) - 1));
    const dstMip = Math.min((filter >>> 16) & (is3dSlice ? 0xF : 0xFF), Math.max(0, (dst.mipLevelCount || 1) - 1));
    const srcMaxZ = src.is3D ? Math.max(1, (src.arrayLayers || 1) >>> srcMip) : (src.arrayLayers || 1);
    const dstMaxZ = dst.is3D ? Math.max(1, (dst.arrayLayers || 1) >>> dstMip) : (dst.arrayLayers || 1);
    const srcLayer = is3dSlice ? 0 : Math.min((filter >>> 24) & 0xF, Math.max(0, srcMaxZ - 1));
    const dstLayer = is3dSlice
      ? Math.min(((filter >>> 26) & 0x3F), Math.max(0, dstMaxZ - 1))
      : Math.min((filter >>> 28) & 0xF, Math.max(0, dstMaxZ - 1));
    const sw = Math.max(1, src.width >>> srcMip), sh = Math.max(1, src.height >>> srcMip);
    const dw = Math.max(1, dst.width >>> dstMip), dh = Math.max(1, dst.height >>> dstMip);
    this.endRenderPass();
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    // Fast path: 1:1 non-flipped same-format copy (supports sub-rects and integer/depth formats)
    const cw = sx1 - sx0, ch = sy1 - sy0;
    const isDepthFmt = src.format.startsWith('depth') || src.format === 'stencil8';
    const fullSubres = sx0 === 0 && sy0 === 0 && dx0 === 0 && dy0 === 0 && cw === sw && ch === sh && cw === dw && ch === dh;
    const isRawCopy = (filt === 2);
    const sameMsaa = src.sampleCount === dst.sampleCount;
    if (!is3dSlice && ((!isDepthFmt && src.sampleCount === 1) || fullSubres) && sameMsaa && src.format === dst.format &&
        sx0 >= 0 && sy0 >= 0 && dx0 >= 0 && dy0 >= 0 && cw > 0 && ch > 0 &&
        (dx1 - dx0) === cw && (dy1 - dy0) === ch &&
        sx0 + cw <= sw && sy0 + ch <= sh && dx0 + cw <= dw && dy0 + ch <= dh &&
        typeof this.#activeEnc.copyTextureToTexture === 'function') {
      const sTex = src.msaaLayerTextures ? src.msaaLayerTextures[Math.min(srcLayer, src.msaaLayerTextures.length - 1)] : src.texture;
      const dTex = dst.msaaLayerTextures ? dst.msaaLayerTextures[Math.min(dstLayer, dst.msaaLayerTextures.length - 1)] : dst.texture;
      const sZ = src.msaaLayerTextures ? 0 : srcLayer;
      const dZ = dst.msaaLayerTextures ? 0 : dstLayer;
      const copyDepth = (!isRawCopy && src.is3D && dst.is3D && srcLayer === 0 && dstLayer === 0)
        ? Math.min(srcMaxZ, dstMaxZ)
        : 1;
      this.#activeEnc.copyTextureToTexture(
        {texture: sTex, mipLevel: srcMip, origin: [sx0, sy0, sZ]},
        {texture: dTex, mipLevel: dstMip, origin: [dx0, dy0, dZ]},
        copyDepth > 1 ? [cw, ch, copyDepth] : [cw, ch],
      );
      if (dst.sampleCount === 1 && !dst.isCube && (dst.arrayLayers || 1) === 1 && (dst.depthColorView || dst.isSampledDepth)) {
        if (!dst.depthColorView) this.#getFilterableDepthView(dst);
        this.#copyDepthToColor(dst);
      }
      this.#lastRenderedImgId = dstId;
      this.#pendingBlitFlush = true;
      return 0;
    }
    // Cross-format bit-exact vkCmdCopyImage between same-bpp formats (incl. uncompressed <-> BC):
    // route through a GPU staging buffer so WebGPU preserves exact bit patterns without float conversion.
    const srcIsBc = src.format.startsWith('bc');
    const dstIsBc = dst.format.startsWith('bc');
    if (isRawCopy && !is3dSlice && !isDepthFmt && !dst.format.startsWith('depth') && dst.format !== 'stencil8' &&
        src.sampleCount === 1 && dst.sampleCount === 1 && src.format !== dst.format &&
        sx0 >= 0 && sy0 >= 0 && dx0 >= 0 && dy0 >= 0 && cw > 0 && ch > 0 &&
        sx0 + cw <= sw && sy0 + ch <= sh &&
        typeof this.#activeEnc.copyTextureToBuffer === 'function' &&
        typeof this.#activeEnc.copyBufferToTexture === 'function') {
      const srcBlk = srcIsBc ? ((src.format.startsWith('bc1-') || src.format.startsWith('bc4-')) ? 8 : 16) : webgpuFormatBytesPerPixel(src.format);
      const dstBlk = dstIsBc ? ((dst.format.startsWith('bc1-') || dst.format.startsWith('bc4-')) ? 8 : 16) : webgpuFormatBytesPerPixel(dst.format);
      const srcCols = srcIsBc ? ((cw + 3) >>> 2) : cw;
      const srcRows = srcIsBc ? ((ch + 3) >>> 2) : ch;
      const srcCopyW = srcIsBc ? (srcCols * 4) : cw;
      const srcCopyH = srcIsBc ? (srcRows * 4) : ch;
      const dstCopyW = dstIsBc ? (srcCols * 4) : srcCols;
      const dstCopyH = dstIsBc ? (srcRows * 4) : srcRows;
      if (srcBlk > 0 && srcBlk === dstBlk &&
          (!srcIsBc || ((sx0 & 3) === 0 && (sy0 & 3) === 0)) &&
          (!dstIsBc || ((dx0 & 3) === 0 && (dy0 & 3) === 0)) &&
          dx0 + dstCopyW <= ((dstIsBc ? ((dw + 3) & ~3) : dw)) &&
          dy0 + dstCopyH <= ((dstIsBc ? ((dh + 3) & ~3) : dh))) {
        const copyDepth = 1;
        const alignedBpr = Math.max(256, Math.ceil((srcCols * srcBlk) / 256) * 256);
        const tmpBuf = this.#device.createBuffer({
          size: alignedBpr * srcRows * copyDepth,
          usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
        });
        this.#activeEnc.copyTextureToBuffer(
          {texture: src.texture, mipLevel: srcMip, origin: [sx0, sy0, srcLayer]},
          {buffer: tmpBuf, bytesPerRow: alignedBpr, rowsPerImage: srcRows},
          [srcCopyW, srcCopyH, copyDepth],
        );
        this.#activeEnc.copyBufferToTexture(
          {buffer: tmpBuf, bytesPerRow: alignedBpr, rowsPerImage: srcRows},
          {texture: dst.texture, mipLevel: dstMip, origin: [dx0, dy0, dstLayer]},
          [dstCopyW, dstCopyH, copyDepth],
        );
        if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
          this.#device.queue.onSubmittedWorkDone().then(() => tmpBuf.destroy());
        }
        this.#lastRenderedImgId = dstId;
        this.#pendingBlitFlush = true;
        return 0;
      }
    }
    let effSrc = src;
    if (src.sampleCount > 1 && dst.sampleCount > 1 && src.sampleCount === dst.sampleCount && !src.format.startsWith('depth') && !dst.format.startsWith('depth')) {
      // Sample-preserving MSAA-to-MSAA copy via @builtin(sample_index) + textureLoad
      const isU = src.format.endsWith('uint'), isI = src.format.endsWith('sint');
      const scTy = isU ? 'u32' : isI ? 'i32' : 'f32';
      const msKey = `ms2ms:${src.format}:${dst.format}:${dst.sampleCount}`;
      let pipe = this.#blitPipelines.get(msKey);
      if (!pipe) {
        const wgsl = `
          @group(0) @binding(0) var t: texture_multisampled_2d<${scTy}>;
          @group(0) @binding(1) var<uniform> off: vec4<i32>;
          @vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
            var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
            return vec4<f32>(p[vi], 0.0, 1.0);
          }
          @fragment fn fs(@builtin(position) pos: vec4<f32>, @builtin(sample_index) si: u32) -> @location(0) vec4<${scTy}> {
            let c = vec2<i32>(i32(pos.x) + off.x, i32(pos.y) + off.y);
            return textureLoad(t, c, i32(si));
          }`;
        const mod = this.#device.createShaderModule({code: wgsl});
        pipe = this.#device.createRenderPipeline({
          layout: 'auto',
          vertex: {module: mod, entryPoint: 'vs'},
          fragment: {module: mod, entryPoint: 'fs', targets: [{format: dst.format}]},
          primitive: {topology: 'triangle-list'},
          multisample: {count: dst.sampleCount},
        });
        this.#blitPipelines.set(msKey, pipe);
      }
      const offBuf = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
      this.#device.queue.writeBuffer(offBuf, 0, new Int32Array([(sx0 - dx0) | 0, (sy0 - dy0) | 0, 0, 0]));
      const srcView = this.#getRtView(src, srcMip, srcLayer);
      const dstView = this.#getRtView(dst, dstMip, dstLayer);
      const bg = this.#device.createBindGroup({
        layout: pipe.getBindGroupLayout(0),
        entries: [
          {binding: 0, resource: srcView},
          {binding: 1, resource: {buffer: offBuf}},
        ],
      });
      const rpass = this.#activeEnc.beginRenderPass({
        colorAttachments: [{view: dstView, loadOp: 'load', storeOp: 'store'}],
      });
      rpass.setViewport(0, 0, dw, dh, 0, 1);
      if (cw > 0 && ch > 0 && typeof rpass.setScissorRect === 'function') {
        rpass.setScissorRect(Math.max(0, dx0), Math.max(0, dy0), Math.min(cw, dw - Math.max(0, dx0)), Math.min(ch, dh - Math.max(0, dy0)));
      }
      rpass.setPipeline(pipe);
      rpass.setBindGroup(0, bg);
      rpass.draw(3, 1, 0, 0);
      rpass.end();
      this.#lastRenderedImgId = dstId;
      this.#pendingBlitFlush = true;
      return 0;
    }
    if (src.sampleCount > 1 && dst.sampleCount === 1 && !src.format.startsWith('depth') && src.format !== 'stencil8') {
      if (src.width === dst.width && src.height === dst.height &&
          sx0 === 0 && sy0 === 0 && sx1 === src.width && sy1 === src.height &&
          dx0 === 0 && dy0 === 0 && dx1 === dw && dy1 === dh &&
          srcLayer === 0 && dstLayer === 0 && dstMip === 0 && dst.sampleCount === 1) {
        return this.resolveImage(srcId, dstId, dw, dh);
      }
      // MSAA resolve to sub-rect or different size/layer: resolve srcLayer to a same-size scratch texture first, then blit.
      if (!src._resolveTex) {
        src._resolveTex = this.#device.createTexture({
          size: [src.width, src.height],
          format: src.format,
          usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC,
        });
        src._resolveView = src._resolveTex.createView();
      }
      const rpass = this.#activeEnc.beginRenderPass({
        colorAttachments: [{view: this.#getRtView(src, 0, srcLayer), resolveTarget: src._resolveView, loadOp: 'load', storeOp: 'store'}],
      });
      rpass.end();
      effSrc = {texture: src._resolveTex, view: src._resolveView, width: src.width, height: src.height,
                format: src.format, mipLevelCount: 1, arrayLayers: 1, is3D: false, sampleCount: 1};
    }
    if (!this.#blitSamplers) {
      this.#blitSamplers = {
        nearest: this.#device.createSampler({magFilter: 'nearest', minFilter: 'nearest'}),
        linear: this.#device.createSampler({magFilter: 'linear', minFilter: 'linear'}),
      };
    }
    if (!this.#blitUbo) {
      this.#blitUbo = this.#device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
    }
    const u0 = sx0 / sw, v0 = sy0 / sh, u1 = sx1 / sw, v1 = sy1 / sh;
    const flipX = dx1 < dx0, flipY = dy1 < dy0;
    const is3D = !!(effSrc.is3D && dst.is3D);
    let effSrcMip = srcMip, effSrcLayer = srcLayer;
    if (effSrc.is3D && !dst.is3D) {
      // Extract the requested Z-slice from the 3D source into a 2D scratch texture so the 2D blit pipeline can sample it.
      const sliceKey = `${effSrc.format}:${sw}x${sh}`;
      if (!effSrc._slice2d || effSrc._slice2d.key !== sliceKey) {
        if (effSrc._slice2d?.tex) effSrc._slice2d.tex.destroy();
        const tex = this.#device.createTexture({
          dimension: '2d',
          size: [sw, sh],
          format: effSrc.format,
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
        });
        effSrc._slice2d = {key: sliceKey, tex, view: tex.createView({dimension: '2d'})};
      }
      const zLayer = Math.min(effSrcLayer, Math.max(0, ((effSrc.arrayLayers || 1) >>> effSrcMip) - 1));
      this.#activeEnc.copyTextureToTexture(
        {texture: effSrc.texture, mipLevel: effSrcMip, origin: [0, 0, zLayer]},
        {texture: effSrc._slice2d.tex, mipLevel: 0, origin: [0, 0, 0]},
        [sw, sh, 1],
      );
      effSrc = {texture: effSrc._slice2d.tex, view: effSrc._slice2d.view, width: sw, height: sh,
                format: effSrc.format, mipLevelCount: 1, arrayLayers: 1, is3D: false, sampleCount: 1};
      effSrcMip = 0;
      effSrcLayer = 0;
    }
    const vx = Math.max(0, Math.min(dx0, dx1)), vy = Math.max(0, Math.min(dy0, dy1));
    const vw = Math.min(dw - vx, Math.abs(dx1 - dx0)), vh = Math.min(dh - vy, Math.abs(dy1 - dy0));
    if ((dst.format.startsWith('depth') || dst.format === 'stencil8') && (src.format.startsWith('depth') || src.format === 'stencil8')) {
      const hasDepth = dst.format.startsWith('depth') && src.format.startsWith('depth');
      const hasSt = dst.format.includes('stencil') && src.format.includes('stencil');
      const isMsaa = src.sampleCount > 1 && dst.sampleCount > 1 && src.sampleCount === dst.sampleCount;
      const sc = isMsaa ? dst.sampleCount : 1;
      const sTex = (isMsaa && src.msaaLayerTextures) ? src.msaaLayerTextures[Math.min(effSrcLayer, src.msaaLayerTextures.length - 1)] : effSrc.texture;
      const sLayer = (isMsaa && src.msaaLayerTextures) ? 0 : effSrcLayer;
      const dDstView = (dst.msaaLayerTextures || dst.mipLevelCount > 1 || dstLayer > 0) ? this.#getRtView(dst, dstMip, dstLayer) : dst.view;
      const dUbo = this.#device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
      this.#device.queue.writeBuffer(dUbo, 0, new Float32Array([flipX ? u1 : u0, flipY ? v1 : v0, flipX ? u0 : u1, flipY ? v0 : v1]));
      const dPass = this.#activeEnc.beginRenderPass({
        colorAttachments: [],
        depthStencilAttachment: {
          view: dDstView,
          ...(dst.format.startsWith('depth') ? {depthLoadOp: 'load', depthStoreOp: 'store'} : {}),
          ...(dst.format.includes('stencil') ? {stencilLoadOp: 'load', stencilStoreOp: 'store'} : {}),
        },
      });
      if (vw > 0 && vh > 0) {
        if (typeof dPass.setViewport === 'function') dPass.setViewport(vx, vy, vw, vh, 0, 1);
        if (typeof dPass.setScissorRect === 'function') dPass.setScissorRect(vx, vy, vw, vh);
      }
      if (hasDepth) {
        const depthKey = `depthBlit:${dst.format}:${sc}`;
        let dPipe = this.#blitPipelines.get(depthKey);
        if (!dPipe) {
          const dCode = isMsaa ? `
            struct BlitRect { uv: vec4<f32> };
            @group(0) @binding(0) var<uniform> rect: BlitRect;
            @group(0) @binding(1) var srcTex: texture_depth_multisampled_2d;
            struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
            @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
              var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
              var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
              var o: VSOut;
              o.pos = vec4(p[vid], 0.0, 1.0);
              o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
              return o;
            }
            @fragment fn fs(in: VSOut, @builtin(sample_index) si: u32) -> @builtin(frag_depth) f32 {
              let dims = vec2<f32>(textureDimensions(srcTex));
              let xy = vec2<i32>(clamp(in.uv, vec2<f32>(0.0), vec2<f32>(0.999999)) * dims);
              return textureLoad(srcTex, xy, i32(si));
            }
          ` : `
            struct BlitRect { uv: vec4<f32> };
            @group(0) @binding(0) var<uniform> rect: BlitRect;
            @group(0) @binding(1) var srcTex: texture_depth_2d;
            struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
            @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
              var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
              var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
              var o: VSOut;
              o.pos = vec4(p[vid], 0.0, 1.0);
              o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
              return o;
            }
            @fragment fn fs(in: VSOut) -> @builtin(frag_depth) f32 {
              let dims = vec2<f32>(textureDimensions(srcTex, 0));
              let xy = vec2<i32>(clamp(in.uv, vec2<f32>(0.0), vec2<f32>(0.999999)) * dims);
              return textureLoad(srcTex, xy, 0);
            }
          `;
          const dMod = this.#device.createShaderModule({code: dCode});
          dPipe = this.#device.createRenderPipeline({
            layout: 'auto',
            vertex: {module: dMod, entryPoint: 'vs'},
            fragment: {module: dMod, entryPoint: 'fs', targets: []},
            depthStencil: {format: dst.format, depthWriteEnabled: true, depthCompare: 'always'},
            primitive: {topology: 'triangle-list'},
            ...(sc > 1 ? {multisample: {count: sc}} : {}),
          });
          this.#blitPipelines.set(depthKey, dPipe);
        }
        const dSrcView = sTex.createView({
          dimension: '2d',
          aspect: 'depth-only',
          baseMipLevel: effSrcMip,
          mipLevelCount: 1,
          baseArrayLayer: sLayer,
          arrayLayerCount: 1,
        });
        const dBg = this.#device.createBindGroup({
          layout: dPipe.getBindGroupLayout(0),
          entries: [{binding: 0, resource: {buffer: dUbo}}, {binding: 1, resource: dSrcView}],
        });
        dPass.setPipeline(dPipe);
        dPass.setBindGroup(0, dBg);
        dPass.draw(3, 1, 0, 0);
      }
      if (hasSt) {
        // Sub-rect stencil copy via 1 zero-clear draw + 8 per-bit masked stencil-replace draws.
        const stClrKey = `stClr:${dst.format}:${sc}`;
        let stClrPipe = this.#blitPipelines.get(stClrKey);
        if (!stClrPipe) {
          const zMod = this.#device.createShaderModule({code: `
            @vertex fn vs(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
              var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
              return vec4(p[vid], 0.0, 1.0);
            }
            @fragment fn fs() {}
          `});
          stClrPipe = this.#device.createRenderPipeline({
            layout: 'auto',
            vertex: {module: zMod, entryPoint: 'vs'},
            fragment: {module: zMod, entryPoint: 'fs', targets: []},
            depthStencil: {
              format: dst.format,
              depthWriteEnabled: false,
              depthCompare: 'always',
              stencilFront: {compare: 'always', passOp: 'zero'},
              stencilBack: {compare: 'always', passOp: 'zero'},
              stencilWriteMask: 0xFF,
            },
            primitive: {topology: 'triangle-list'},
            ...(sc > 1 ? {multisample: {count: sc}} : {}),
          });
          this.#blitPipelines.set(stClrKey, stClrPipe);
        }
        dPass.setPipeline(stClrPipe);
        dPass.draw(3, 1, 0, 0);
        const stSrcView = sTex.createView({
          dimension: '2d',
          aspect: 'stencil-only',
          baseMipLevel: effSrcMip,
          mipLevelCount: 1,
          baseArrayLayer: sLayer,
          arrayLayerCount: 1,
        });
        if (typeof dPass.setStencilReference === 'function') dPass.setStencilReference(0xFF);
        for (let bit = 0; bit < 8; ++bit) {
          const stKey = `stBit:${dst.format}:${sc}:${bit}`;
          let stPipe = this.#blitPipelines.get(stKey);
          if (!stPipe) {
            const stCode = isMsaa ? `
              struct BlitRect { uv: vec4<f32> };
              @group(0) @binding(0) var<uniform> rect: BlitRect;
              @group(0) @binding(1) var srcTex: texture_multisampled_2d<u32>;
              struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
              @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
                var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
                var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
                var o: VSOut;
                o.pos = vec4(p[vid], 0.0, 1.0);
                o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
                return o;
              }
              @fragment fn fs(in: VSOut, @builtin(sample_index) si: u32) {
                let dims = vec2<f32>(textureDimensions(srcTex));
                let xy = vec2<i32>(clamp(in.uv, vec2<f32>(0.0), vec2<f32>(0.999999)) * dims);
                let v = textureLoad(srcTex, xy, i32(si)).r;
                if (((v >> ${bit}u) & 1u) == 0u) { discard; }
              }
            ` : `
              struct BlitRect { uv: vec4<f32> };
              @group(0) @binding(0) var<uniform> rect: BlitRect;
              @group(0) @binding(1) var srcTex: texture_2d<u32>;
              struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
              @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
                var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
                var t = array<vec2<f32>, 3>(vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
                var o: VSOut;
                o.pos = vec4(p[vid], 0.0, 1.0);
                o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
                return o;
              }
              @fragment fn fs(in: VSOut) {
                let dims = vec2<f32>(textureDimensions(srcTex, 0));
                let xy = vec2<i32>(clamp(in.uv, vec2<f32>(0.0), vec2<f32>(0.999999)) * dims);
                let v = textureLoad(srcTex, xy, 0).r;
                if (((v >> ${bit}u) & 1u) == 0u) { discard; }
              }
            `;
            const stMod = this.#device.createShaderModule({code: stCode});
            stPipe = this.#device.createRenderPipeline({
              layout: 'auto',
              vertex: {module: stMod, entryPoint: 'vs'},
              fragment: {module: stMod, entryPoint: 'fs', targets: []},
              depthStencil: {
                format: dst.format,
                depthWriteEnabled: false,
                depthCompare: 'always',
                stencilFront: {compare: 'always', passOp: 'replace'},
                stencilBack: {compare: 'always', passOp: 'replace'},
                stencilWriteMask: 1 << bit,
              },
              primitive: {topology: 'triangle-list'},
              ...(sc > 1 ? {multisample: {count: sc}} : {}),
            });
            this.#blitPipelines.set(stKey, stPipe);
          }
          const stBg = this.#device.createBindGroup({
            layout: stPipe.getBindGroupLayout(0),
            entries: [{binding: 0, resource: {buffer: dUbo}}, {binding: 1, resource: stSrcView}],
          });
          dPass.setPipeline(stPipe);
          dPass.setBindGroup(0, stBg);
          dPass.draw(3, 1, 0, 0);
        }
      }
      dPass.end();
      if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
        this.#device.queue.onSubmittedWorkDone().then(() => dUbo.destroy());
      }
      this.#lastRenderedImgId = dstId;
      this.#pendingBlitFlush = true;
      return 0;
    }
    const pipe = this.#getBlitPipeline(dst.format, is3D);
    const srcView = (effSrc.mipLevelCount > 1 || effSrcLayer > 0) ? this.#getRtView(effSrc, effSrcMip, effSrcLayer) : effSrc.view;
    const dstView = (dst.mipLevelCount > 1 || dstLayer > 0) ? this.#getRtView(dst, dstMip, dstLayer) : dst.view;
    if (is3D) {
      const dstDepth = Math.max(1, (dst.arrayLayers || 1) >>> dstMip);
      const zStart = is3dSlice ? dstLayer : 0;
      const zEnd = is3dSlice ? Math.min(dstDepth, dstLayer + 1) : dstDepth;
      const explicitZNorm = is3dSlice ? ((((filter >>> 1) & 0x7F) | (((filter >>> 12) & 0xF) << 7) | (((filter >>> 21) & 0x1F) << 11)) / 65535.0) : null;
      for (let dz = zStart; dz < zEnd; ++dz) {
        const ubo = this.#device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
        this.#device.queue.writeBuffer(ubo, 0, new Float32Array([
          flipX ? u1 : u0, flipY ? v1 : v0, flipX ? u0 : u1, flipY ? v0 : v1,
          explicitZNorm !== null ? explicitZNorm : ((dz + 0.5) / dstDepth), 0, 0, 0,
        ]));
        const isInt3d = dst.format.endsWith('uint') || dst.format.endsWith('sint') || dst.format === 'stencil8';
        const bgEntries3d = [
          {binding: 0, resource: {buffer: ubo}},
          {binding: 1, resource: srcView},
        ];
        if (!isInt3d) {
          bgEntries3d.push({binding: 2, resource: filt === 0 ? this.#blitSamplers.nearest : this.#blitSamplers.linear});
        }
        const bg = this.#device.createBindGroup({
          layout: pipe.getBindGroupLayout(0),
          entries: bgEntries3d,
        });
        const pass = this.#activeEnc.beginRenderPass({
          colorAttachments: [{view: dstView, depthSlice: dz, loadOp: 'load', storeOp: 'store'}],
        });
        if (vw > 0 && vh > 0) {
          if (typeof pass.setViewport === 'function') pass.setViewport(vx, vy, vw, vh, 0, 1);
          if (typeof pass.setScissorRect === 'function') pass.setScissorRect(vx, vy, vw, vh);
        }
        pass.setPipeline(pipe);
        pass.setBindGroup(0, bg);
        pass.draw(3, 1, 0, 0);
        pass.end();
        if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
          this.#device.queue.onSubmittedWorkDone().then(() => ubo.destroy());
        }
      }
      this.#lastRenderedImgId = dstId;
      this.#pendingBlitFlush = true;
      return 0;
    }
    const uvRect = new Float32Array([flipX ? u1 : u0, flipY ? v1 : v0, flipX ? u0 : u1, flipY ? v0 : v1]);
    const ubo = this.#device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
    this.#device.queue.writeBuffer(ubo, 0, uvRect);
    const isIntDst = dst.format.endsWith('uint') || dst.format.endsWith('sint') || dst.format === 'stencil8';
    const bgEntries = [
      {binding: 0, resource: {buffer: ubo}},
      {binding: 1, resource: srcView},
    ];
    if (!isIntDst) {
      bgEntries.push({binding: 2, resource: filt === 0 ? this.#blitSamplers.nearest : this.#blitSamplers.linear});
    }
    const bg = this.#device.createBindGroup({
      layout: pipe.getBindGroupLayout(0),
      entries: bgEntries,
    });
    const pass = this.#activeEnc.beginRenderPass({
      colorAttachments: [{view: dstView, loadOp: 'load', storeOp: 'store'}],
    });
    if (vw > 0 && vh > 0) {
      if (typeof pass.setViewport === 'function') pass.setViewport(vx, vy, vw, vh, 0, 1);
      if (typeof pass.setScissorRect === 'function') pass.setScissorRect(vx, vy, vw, vh);
    }
    pass.setPipeline(pipe);
    pass.setBindGroup(0, bg);
    pass.draw(3, 1, 0, 0);
    pass.end();
    if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
      this.#device.queue.onSubmittedWorkDone().then(() => ubo.destroy());
    }
    this.#lastRenderedImgId = dstId;
    this.#pendingBlitFlush = true;
    return 0;
  }

  resolveImage(srcId, dstId, width = 0, height = 0, wake = null) {
    if (srcId === 0xFFFFFFFD) {
      if (!this.#occlusionQuerySet || !this.#queryResolveBuf) return 0;
      const dstBuf = this.#buffers.get(dstId);
      if (!dstBuf) return -22;
      const firstSlot = width & 0xFFFF;
      const rawCnt = (width >>> 16) & 0xFFFF;
      const off = (height & 0x3FFF) << 2;
      const rawStride = ((height >>> 14) & 0x1FFF) << 2;
      const flags = (height >>> 27) & 0x0F;
      const isUnwritten = (height & 0x80000000) !== 0;
      const is64 = (flags & 1) !== 0;
      const withAvail = (flags & 4) !== 0;
      const elemBytes = is64 ? 8 : 4;
      const stride = rawStride || (withAvail ? elemBytes * 2 : elemBytes);
      if (!rawCnt || firstSlot >= 1024) return 0;
      const cnt = Math.min(rawCnt, 1024 - firstSlot);
      if (isUnwritten) {
        if (withAvail) {
          if (!this.#queryAvailZeroBuf) {
            this.#queryAvailZeroBuf = this.#device.createBuffer({
              size: 8,
              usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
            });
            this.#device.queue.writeBuffer(this.#queryAvailZeroBuf, 0, new Uint32Array([0, 0]));
          }
          this.endRenderPass();
          if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
          for (let i = 0; i < cnt; ++i) {
            const dOff = off + i * stride;
            if (dOff + elemBytes * 2 <= dstBuf.size) {
              this.#activeEnc.copyBufferToBuffer(this.#queryAvailZeroBuf, 0, dstBuf.gpu, dOff + elemBytes, elemBytes);
            }
            if (dstBuf.shadow && dOff + elemBytes * 2 <= dstBuf.shadow.byteLength) {
              dstBuf.shadow.fill(0, dOff + elemBytes, dOff + elemBytes * 2);
            }
          }
          dstBuf.encGen = this.#encGen;
          dstBuf.gpuWritten = true;
        }
        return 0;
      }
      if (withAvail && !this.#queryAvailOneBuf) {
        this.#queryAvailOneBuf = this.#device.createBuffer({
          size: 8,
          usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
        });
        this.#device.queue.writeBuffer(this.#queryAvailOneBuf, 0, new Uint32Array([1, 0]));
      }
      this.endRenderPass();
      if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
      this.#activeEnc.resolveQuerySet(this.#occlusionQuerySet, firstSlot, cnt, this.#queryResolveBuf, 0);
      if (is64 && !withAvail && stride === 8 && off + cnt * 8 <= dstBuf.size) {
        this.#activeEnc.copyBufferToBuffer(this.#queryResolveBuf, 0, dstBuf.gpu, off, cnt * 8);
      } else {
        for (let i = 0; i < cnt; ++i) {
          const dOff = off + i * stride;
          if (dOff + elemBytes <= dstBuf.size) {
            this.#activeEnc.copyBufferToBuffer(this.#queryResolveBuf, i * 8, dstBuf.gpu, dOff, elemBytes);
          }
          if (withAvail && dOff + elemBytes * 2 <= dstBuf.size) {
            this.#activeEnc.copyBufferToBuffer(this.#queryAvailOneBuf, 0, dstBuf.gpu, dOff + elemBytes, elemBytes);
          }
        }
      }
      const stageBytes = Math.max(8, cnt * 8);
      const stage = this.#device.createBuffer({
        size: stageBytes,
        usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
      });
      this.#activeEnc.copyBufferToBuffer(this.#queryResolveBuf, 0, stage, 0, stageBytes);
      dstBuf.encGen = this.#encGen;
      dstBuf.gpuWritten = true;
      this.flushFrame();
      if (typeof stage.mapAsync === 'function') {
        this.#pendingReads++;
        stage.mapAsync(globalThis.GPUMapMode ? GPUMapMode.READ : 1).then(() => {
          const mapped = new Uint8Array(stage.getMappedRange());
          for (let i = 0; i < cnt; ++i) {
            const dstOff = off + i * stride;
            if (dstOff + elemBytes <= dstBuf.shadow.byteLength) {
              dstBuf.shadow.set(mapped.subarray(i * 8, i * 8 + elemBytes), dstOff);
            }
            if (withAvail && dstOff + elemBytes * 2 <= dstBuf.shadow.byteLength) {
              dstBuf.shadow.fill(0, dstOff + elemBytes, dstOff + elemBytes * 2);
              dstBuf.shadow[dstOff + elemBytes] = 1;
            }
          }
          if (typeof stage.unmap === 'function') stage.unmap();
        }).catch(() => {}).finally(() => {
          stage.destroy();
          this.#pendingReads = Math.max(0, this.#pendingReads - 1);
          if (wake) wake();
        });
      } else {
        stage.destroy();
      }
      return 0;
    }
    const src = this.#images.get(srcId), dst = this.#images.get(dstId);
    if (!src || !dst) return -22;
    this.endRenderPass();
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    const w = (width & 0xFFFF) || Math.min(src.width, dst.width);
    const h = (height & 0xFFFF) || Math.min(src.height, dst.height);
    const dstX = (width >>> 16) & 0xFFFF;
    const dstY = (height >>> 16) & 0xFFFF;
    const layerCount = Math.min(src.arrayLayers || 1, dst.arrayLayers || 1);
    if (src.sampleCount > 1 && dst.sampleCount === 1) {
      if (src.width === dst.width && src.height === dst.height && dstX === 0 && dstY === 0) {
        for (let layer = 0; layer < layerCount; ++layer) {
          const pass = this.#activeEnc.beginRenderPass({
            colorAttachments: [{view: this.#getRtView(src, 0, layer), resolveTarget: this.#getRtView(dst, 0, layer), loadOp: 'load', storeOp: 'store'}],
          });
          pass.end();
        }
      } else {
        if (!src._resolveTex) {
          src._resolveTex = this.#device.createTexture({
            size: [src.width, src.height],
            format: src.format,
            usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC,
          });
          src._resolveView = src._resolveTex.createView();
        }
        const cw = Math.min(w, src.width, Math.max(0, dst.width - dstX));
        const ch = Math.min(h, src.height, Math.max(0, dst.height - dstY));
        for (let layer = 0; layer < layerCount; ++layer) {
          const pass = this.#activeEnc.beginRenderPass({
            colorAttachments: [{view: this.#getRtView(src, 0, layer), resolveTarget: src._resolveView, loadOp: 'load', storeOp: 'store'}],
          });
          pass.end();
          if (cw > 0 && ch > 0 && typeof this.#activeEnc.copyTextureToTexture === 'function') {
            this.#activeEnc.copyTextureToTexture(
              {texture: src._resolveTex},
              {texture: dst.texture, origin: [dstX, dstY, layer]},
              [cw, ch, 1],
            );
          }
        }
      }
    } else if (typeof this.#activeEnc.copyTextureToTexture === 'function') {
      const cw = Math.min(w, src.width, Math.max(0, dst.width - dstX));
      const ch = Math.min(h, src.height, Math.max(0, dst.height - dstY));
      if (cw > 0 && ch > 0) {
        this.#activeEnc.copyTextureToTexture({texture: src.texture}, {texture: dst.texture, origin: [dstX, dstY, 0]}, [cw, ch, layerCount]);
      }
    }
    this.#lastRenderedImgId = dstId;
    return 0;
  }

  #uploadDepthFromBuffer(buf, img, width, height, bytesPerRow, dstX, dstY, dstZ, mipLevel, isD16DepthCopy = false) {
    if (!buf.shadow || width <= 0 || height <= 0) return 0;
    const mip = Math.min(mipLevel, Math.max(0, (img.mipLevelCount || 1) - 1));
    const layer = Math.min(dstZ, Math.max(0, (img.arrayLayers || 1) - 1));
    const mw = Math.max(1, img.width >>> mip);
    const mh = Math.max(1, img.height >>> mip);
    const w = Math.min(width, Math.max(0, mw - dstX));
    const h = Math.min(height, Math.max(0, mh - dstY));
    if (w <= 0 || h <= 0) return 0;
    let f32Data;
    if (img.format === 'depth32float' || img.format === 'depth32float-stencil8') {
      // Vulkan VkBufferImageCopy copies only the depth aspect (4B f32/px), never interleaved stencil.
      const bpp = 4;
      const bpr = Math.max(bytesPerRow || 0, width * bpp);
      if (bpr === w * 4 && w * h * 4 <= buf.shadow.byteLength) {
        f32Data = buf.shadow.subarray(0, w * h * 4);
      } else {
        const out = new Float32Array(w * h);
        const dv = new DataView(buf.shadow.buffer, buf.shadow.byteOffset, buf.shadow.byteLength);
        for (let y = 0; y < h; ++y) {
          const rowOff = y * bpr;
          for (let x = 0; x < w; ++x) {
            const off = rowOff + x * bpp;
            out[y * w + x] = (off + 4 <= buf.shadow.byteLength) ? dv.getFloat32(off, true) : 0;
          }
        }
        f32Data = new Uint8Array(out.buffer);
      }
    } else if (img.format === 'depth16unorm' || isD16DepthCopy) {
      const bpr = Math.max(bytesPerRow || 0, width * 2);
      const out = new Float32Array(w * h);
      const dv = new DataView(buf.shadow.buffer, buf.shadow.byteOffset, buf.shadow.byteLength);
      for (let y = 0; y < h; ++y) {
        const rowOff = y * bpr;
        for (let x = 0; x < w; ++x) {
          const off = rowOff + x * 2;
          out[y * w + x] = (off + 2 <= buf.shadow.byteLength) ? (dv.getUint16(off, true) / 65535.0) : 0;
        }
      }
      f32Data = new Uint8Array(out.buffer);
    } else {
      // depth24plus / depth24plus-stencil8 (VK_FORMAT_D24_UNORM_S8_UINT / X8_D24_UNORM_PACK32)
      const bpr = Math.max(bytesPerRow || 0, width * 4);
      const out = new Float32Array(w * h);
      const dv = new DataView(buf.shadow.buffer, buf.shadow.byteOffset, buf.shadow.byteLength);
      for (let y = 0; y < h; ++y) {
        const rowOff = y * bpr;
        for (let x = 0; x < w; ++x) {
          const off = rowOff + x * 4;
          out[y * w + x] = (off + 4 <= buf.shadow.byteLength) ? ((dv.getUint32(off, true) & 0x00FFFFFF) / 16777215.0) : 0;
        }
      }
      f32Data = new Uint8Array(out.buffer);
    }
    this.flushFrame();
    const srcTex = this.#device.createTexture({
      size: [w, h],
      format: 'r32float',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    this.#device.queue.writeTexture(
      {texture: srcTex},
      f32Data,
      {bytesPerRow: w * 4, rowsPerImage: h},
      [w, h],
    );
    const sc = img.sampleCount || 1;
    const upKey = `${img.format}:${sc}`;
    let pipe = this.#depthUploadPipes.get(upKey);
    if (!pipe) {
      const mod = this.#device.createShaderModule({
        code: `
          @group(0) @binding(0) var srcTex: texture_2d<f32>;
          @group(0) @binding(1) var<uniform> ofs: vec4<i32>;
          @vertex fn vs(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
            var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
            return vec4<f32>(p[vid], 0.0, 1.0);
          }
          @fragment fn fs(@builtin(position) pos: vec4<f32>) -> @builtin(frag_depth) f32 {
            let c = vec2<i32>(i32(pos.x) - ofs.x, i32(pos.y) - ofs.y);
            return clamp(textureLoad(srcTex, c, 0).r, 0.0, 1.0);
          }
        `,
      });
      pipe = this.#device.createRenderPipeline({
        layout: 'auto',
        vertex: {module: mod, entryPoint: 'vs'},
        fragment: {module: mod, entryPoint: 'fs', targets: []},
        primitive: {topology: 'triangle-list'},
        depthStencil: {format: img.format, depthWriteEnabled: true, depthCompare: 'always'},
        ...(sc > 1 ? {multisample: {count: sc}} : {}),
      });
      this.#depthUploadPipes.set(upKey, pipe);
    }
    const ubo = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
    this.#device.queue.writeBuffer(ubo, 0, new Int32Array([dstX, dstY, 0, 0]));
    const bg = this.#device.createBindGroup({
      layout: pipe.getBindGroupLayout(0),
      entries: [
        {binding: 0, resource: srcTex.createView()},
        {binding: 1, resource: {buffer: ubo}},
      ],
    });
    const hasStencil = img.format.includes('stencil');
    const dstView = this.#getRtView(img, mip, layer);
    const enc = this.#device.createCommandEncoder();
    const pass = enc.beginRenderPass({
      colorAttachments: [],
      depthStencilAttachment: {
        view: dstView,
        depthLoadOp: 'load',
        depthStoreOp: 'store',
        ...(hasStencil ? {stencilLoadOp: 'load', stencilStoreOp: 'store'} : {}),
      },
    });
    pass.setViewport(dstX, dstY, w, h, 0, 1);
    pass.setScissorRect(dstX, dstY, w, h);
    pass.setPipeline(pipe);
    pass.setBindGroup(0, bg);
    pass.draw(3);
    pass.end();
    if (this.#pendingReinterpWritebacks && this.#pendingReinterpWritebacks.length > 0) {
      for (const wb of this.#pendingReinterpWritebacks) {
        enc.copyTextureToBuffer(
          {texture: wb.re.tex, mipLevel: 0, origin: [0, 0, 0]},
          {buffer: wb.re.buf, bytesPerRow: wb.bpr, rowsPerImage: wb.h},
          [wb.w, wb.h, wb.layers],
        );
        enc.copyBufferToTexture(
          {buffer: wb.re.buf, bytesPerRow: wb.bpr, rowsPerImage: wb.h},
          {texture: wb.img.texture, mipLevel: wb.bm, origin: [0, 0, wb.bl]},
          [wb.w, wb.h, wb.layers],
        );
      }
      this.#pendingReinterpWritebacks.length = 0;
    }
    this.#device.queue.submit([enc.finish()]);
    srcTex.destroy();
    ubo.destroy();
    if (img.sampleCount === 1 && (img.depthColorView || img.isSampledDepth)) {
      if (!img.depthColorTex) this.#getFilterableDepthView(img);
      this.#copyDepthToColor(img);
    }
    return 0;
  }

  #getFilterableDepthView(img, wantDim = null) {
    const layers = img.arrayLayers || 1;
    const newlyCreated = !img.depthColorTex;
    if (newlyCreated) {
      img.depthColorTex = this.#device.createTexture({
        size: layers > 1 ? [img.width, img.height, layers] : [img.width, img.height],
        format: 'rgba16float',
        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING,
      });
      img.depthColorView = img.depthColorTex.createView(layers > 1 ? {dimension: img.isCube ? 'cube' : '2d-array'} : undefined);
      img.depthColorSubViews = new Map();
      if (!this.#activePass) this.#copyDepthToColor(img);
    }
    const dim = wantDim || (img.isCube ? 'cube' : (layers > 1 ? '2d-array' : '2d'));
    if (dim === '2d' && layers === 1) return img.depthColorView;
    if (!img.depthColorSubViews) img.depthColorSubViews = new Map();
    let v = img.depthColorSubViews.get(dim);
    if (!v) {
      v = img.depthColorTex.createView({dimension: dim, ...(dim === '2d' ? {arrayLayerCount: 1} : {})});
      img.depthColorSubViews.set(dim, v);
    }
    return v;
  }

  #copyDepthToColor(img) {
    if (!img || !img.depthColorTex || !img.texture) return;
    if (!this.#depthCopyPipe) {
      const mod = this.#device.createShaderModule({code: `
        @vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
          let p = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
          return vec4<f32>(p[vi], 0.0, 1.0);
        }
        @group(0) @binding(0) var dtex: texture_depth_2d;
        @fragment fn fs(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
          let d = textureLoad(dtex, vec2<i32>(pos.xy), 0);
          return vec4<f32>(d, d, d, 1.0);
        }
      `});
      this.#depthCopyPipe = this.#device.createRenderPipeline({
        layout: 'auto',
        vertex: {module: mod, entryPoint: 'vs'},
        fragment: {module: mod, entryPoint: 'fs', targets: [{format: 'rgba16float'}]},
        primitive: {topology: 'triangle-list'},
      });
    }
    const ownEnc = !this.#activeEnc;
    const enc = ownEnc ? this.#device.createCommandEncoder() : this.#activeEnc;
    const layers = img.arrayLayers || 1;
    try {
      for (let l = 0; l < layers; ++l) {
        const srcView = layers === 1 && img.sampleView
          ? img.sampleView
          : img.texture.createView({
              dimension: '2d',
              baseMipLevel: 0,
              mipLevelCount: 1,
              baseArrayLayer: l,
              arrayLayerCount: 1,
              ...(img.format.includes('stencil') ? {aspect: 'depth-only'} : {}),
            });
        const dstView = layers === 1
          ? img.depthColorView
          : img.depthColorTex.createView({dimension: '2d', baseArrayLayer: l, arrayLayerCount: 1});
        const bg = this.#device.createBindGroup({
          layout: this.#depthCopyPipe.getBindGroupLayout(0),
          entries: [{binding: 0, resource: srcView}],
        });
        const pass = enc.beginRenderPass({
          colorAttachments: [{view: dstView, loadOp: 'clear', storeOp: 'store', clearValue: {r: 1, g: 1, b: 1, a: 1}}],
        });
        pass.setPipeline(this.#depthCopyPipe);
        pass.setBindGroup(0, bg);
        pass.draw(3, 1, 0, 0);
        pass.end();
      }
      if (ownEnc) this.#device.queue.submit([enc.finish()]);
    } catch {}
  }

  endRenderPass() {
    if (this.#activePass) {
      if (this.#occQueryActive && typeof this.#activePass.endOcclusionQuery === 'function') {
        this.#activePass.endOcclusionQuery();
        this.#occQueryActive = false;
      }
      this.#usedOccQueries.clear();
      this.#activePass.end();
      this.#activePass = null;
      if (this.#activeEnc && this.#activeColorRefs.length > 0) {
        for (const ref of this.#activeColorRefs) {
          if (!ref || !ref.resolveRef) continue;
          const extraLayers = Math.min(
            (ref.img.arrayLayers || 1) - ref.layer,
            (ref.resolveRef.img.arrayLayers || 1) - ref.resolveRef.layer,
          );
          for (let li = 1; li < extraLayers; ++li) {
            const rp = this.#activeEnc.beginRenderPass({
              colorAttachments: [{
                view: this.#getRtView(ref.img, ref.mip, ref.layer + li, ref.fmt),
                resolveTarget: this.#getRtView(ref.resolveRef.img, ref.resolveRef.mip, ref.resolveRef.layer + li, ref.resolveRef.fmt),
                loadOp: 'load',
                storeOp: 'store',
              }],
            });
            rp.end();
          }
        }
      }
      const dImg = this.#activeDepthImg;
      this.#activeDepthImg = null;
      this.#activeRpLoadDesc = null;
      this.#activeColorImgIds.clear();
      this.#inputAttachmentCopies = null;
      this.#passPipeline = null;
      this.#passBindGroups.length = 0;
      this.#pendingViewport = null;
      this.#pendingScissor = null;
      if (dImg && dImg.sampleCount === 1 && !dImg.isCube && (dImg.arrayLayers || 1) === 1 && (dImg.depthColorView || dImg.isSampledDepth)) {
        if (!dImg.depthColorView) this.#getFilterableDepthView(dImg);
        this.#copyDepthToColor(dImg);
      }
    }
  }

  flushFrame(wake = null) {
    this.#unalignedVbPos = 0;
    const wakeFn = wake || this.#wake;
    this.endRenderPass();
    if (this.#activeEnc) {
      this.#device.queue.submit([this.#activeEnc.finish()]);
      this.#activeEnc = null;
      this.#encGen++;
    }
    if (this.#pendingFsStorageReads.size > 0) {
      const reads = Array.from(this.#pendingFsStorageReads.values());
      this.#pendingFsStorageReads.clear();
      for (const r of reads) {
        const buf = this.#buffers.get(r.bufId);
        if (!buf) continue;
        buf.gpuWritten = true;
        this.#pendingReads++;
        this.readBuffer(r.bufId, r.off, r.len).then(data => {
          if (data && r.off + data.byteLength <= buf.shadow.byteLength) buf.shadow.set(data, r.off);
        }).catch(() => {}).finally(() => {
          this.#pendingReads = Math.max(0, this.#pendingReads - 1);
          if (this.#pendingReads === 0 && wakeFn) wakeFn();
        });
      }
    }
  }

  #bindGraphicsResources(pass, pipeObj, bindings) {
    if (!bindings || bindings.length === 0) return;
    const used = pipeObj.usedBindings;
    const strict = Boolean(pipeObj.strictBindings || (used && used.size > 0));
    if (strict && used && used.size === 0) return;
    const activeGroups = this.#bgActiveGroups;
    activeGroups.length = 0;
    const seenStorageTex = new Set();
    const dedupStorageView = (g, slot, img, view, tag) => {
      if (!pipeObj.storageTexBindings?.has(`${g}:${slot}`)) return {view, tag};
      if (!seenStorageTex.has(img.texture)) {
        seenStorageTex.add(img.texture);
        return {view, tag};
      }
      const dk = `${img.format}:${img.dimension}:${g}:${slot}`;
      let dv = this.#dummyStorageTex.get(dk);
      if (!dv) {
        const dt = this.#device.createTexture({
          dimension: img.dimension === '3d' ? '3d' : '2d',
          size: img.dimension === '3d' ? [1, 1, 1] : [1, 1],
          format: img.format,
          usage: GPUTextureUsage.STORAGE_BINDING | GPUTextureUsage.TEXTURE_BINDING,
        });
        dv = dt.createView({dimension: img.dimension === '3d' ? '3d' : '2d'});
        this.#dummyStorageTex.set(dk, dv);
      }
      return {view: dv, tag: `DS:${dk}`};
    };
    const addEntry = (g, slot, resource, tag) => {
      let grp = this.#bgGroupPool[g];
      if (!grp) { grp = {entries: [], key: '', active: false}; this.#bgGroupPool[g] = grp; }
      if (!grp.active) {
        grp.active = true;
        grp.entries.length = 0;
        grp.key = `${pipeObj.gen ?? pipeObj.id}:${g}`;
        activeGroups.push(g);
      }
      const entries = grp.entries;
      for (let i = 0; i < entries.length; ++i) {
        if (entries[i].binding === slot) return;
      }
      entries.push({binding: slot, resource});
      grp.key += `|${slot}:${tag}`;
    };
    // Detect buffers bound to multiple storage slots in this draw/dispatch (with at least one
    // writable binding) so we respect their exact subrange without shrinking read-only UBO/storage buffers.
    let multiStorageBufs = null;
    if (bindings.length > 1) {
      const seen = new Map();
      const hasWritable = new Set();
      for (const b of bindings) {
        if ((b.binding & 0x80000000) !== 0 || !b.bufId) continue;
        const bg = (b.group ?? ((b.binding >>> 16) & 0x7fff)) >>> 0;
        const bs = b.binding & 0xffff;
        const bk = `${bg}:${bs}`;
        if (used?.get(bk) !== 'storage') continue;
        if (!pipeObj.writableStorageBindings || pipeObj.writableStorageBindings.has(bk)) {
          hasWritable.add(b.bufId);
        }
        seen.set(b.bufId, (seen.get(b.bufId) || 0) + 1);
      }
      for (const [bid, c] of seen) {
        if (c > 1 && hasWritable.has(bid)) {
          if (!multiStorageBufs) multiStorageBufs = new Set();
          multiStorageBufs.add(bid);
        }
      }
    }
    let flatRemap = null;
    if (used && used.size > 0) {
      const provided = new Set();
      for (const b of bindings) {
        const rawB = b.binding >>> 0;
        const bg = (b.group ?? ((rawB >>> 16) & 0x7fff)) >>> 0;
        provided.add(`${bg}:${rawB & 0xffff}`);
      }
      for (const key of used.keys()) {
        if (provided.has(key)) continue;
        const ci = key.indexOf(':');
        const bg = Number(key.slice(0, ci));
        const fs = Number(key.slice(ci + 1));
        const isSamp = fs >= 512;
        const baseFs = isSamp ? fs - 512 : fs;
        if (baseFs >= 33 && baseFs < 32 + 16 * 24) {
          const base = Math.floor((baseFs - 32) / 24);
          const elem = (baseFs - 32) % 24;
          if (elem >= 1) {
            const consec = base + elem;
            const ck = `${bg}:${consec}`;
            if (provided.has(ck) && !used.has(ck)) {
              if (!flatRemap) flatRemap = new Map();
              flatRemap.set(ck, baseFs);
            }
          }
        }
      }
    }
    for (const b of bindings) {
      const rawB = b.binding >>> 0;
      const isImgSamp = (rawB & 0x80000000) !== 0;
      const g = (b.group ?? ((rawB >>> 16) & 0x7fff)) >>> 0;
      const rawSlot = rawB & 0xffff;
      const slot = pipeObj.bindingRemap?.get(`${g}:${rawSlot}`) ?? flatRemap?.get(`${g}:${rawSlot}`) ?? rawSlot;
      if (isImgSamp) {
        const rawOff = Number(b.offset || 0);
        const rawRng = Number(b.range || 0);
        const imgId = rawOff >>> 0;
        const sampId = rawRng >>> 0;
        const baseMip = Math.floor(rawRng / 0x100000000) & 0xff;
        const baseLayer = Math.floor(rawRng / 0x10000000000) & 0xff;
        const isSrgbView = (Math.floor(rawRng / 0x1000000000000) & 1) !== 0;
        const mipCount = Math.floor(rawRng / 0x2000000000000) & 0xf;
        const layerCount = Math.floor(rawOff / 0x1000000000000) & 0x1f;
        const img = imgId ? this.#images.get(imgId) : null;
        const samp = sampId ? this.#samplers.get(sampId) : null;
        const k = used?.get(`${g}:${slot}`);
        if (img && (!strict || k === 'texture')) {
          img.boundInBg = true;
          let view;
          let tag = `I${imgId}`;
          const inputCopy = (pass === this.#activePass) ? this.#inputAttachmentCopies?.get(imgId) : null;
          if (inputCopy) {
            const wantUintTex = Boolean(pipeObj.uintTexBindings?.has(`${g}:${slot}`));
            const wantDepthTex = Boolean(pipeObj.depthTexBindings?.has(`${g}:${slot}`));
            if (wantUintTex && inputCopy._inCopyStencilView) {
              view = inputCopy._inCopyStencilView;
              tag = `ICS${imgId}`;
            } else if (inputCopy._inCopyDepthView) {
              if (wantDepthTex || !pipeObj.sampledFloatTexBindings?.has(`${g}:${slot}`)) {
                view = inputCopy._inCopyDepthView;
                tag = `ICD${imgId}`;
              } else {
                const wantDim = pipeObj.texDims?.get(`${g}:${slot}`);
                view = this.#getFilterableDepthView(img, wantDim);
                tag = `ICFD${imgId}:${wantDim || ''}`;
              }
            } else {
              view = inputCopy._inCopyView;
              tag = `IC${imgId}`;
            }
            addEntry(g, slot, view, tag);
            if (samp && (!strict || used?.get(`${g}:${slot + 512}`) === 'sampler')) {
              const sRes = (wantDepthTex && samp._cmpSampler) ? samp._cmpSampler : samp;
              addEntry(g, slot + 512, sRes, `S${sampId}`);
            }
            continue;
          }
          const wantDim = pipeObj.texDims?.get(`${g}:${slot}`);
          const wantDepthTex = Boolean(pipeObj.depthTexBindings?.has(`${g}:${slot}`));
          const wantSrgb = isSrgbView && (img.format === 'rgba8unorm' || img.format === 'bgra8unorm');
          const wantLinear = !isSrgbView && (img.format === 'rgba8unorm-srgb' || img.format === 'bgra8unorm-srgb');
          const wantUintTex = Boolean(pipeObj.uintTexBindings?.has(`${g}:${slot}`));
          const wantSintTex = Boolean(pipeObj.sintTexBindings?.has(`${g}:${slot}`));
          const isUintImg = Boolean(img.format && img.format.endsWith('uint'));
          const isSintImg = Boolean(img.format && img.format.endsWith('sint'));
          const isFloatImg = Boolean(img.format && !img.format.startsWith('depth') && img.format !== 'stencil8' && !isUintImg && !isSintImg);
          const wantFloatTex = !wantUintTex && !wantSintTex && !wantDepthTex;
          const need2DOf3D = Boolean(img.is3D && (wantDim === '2d' || wantDim === '2d-array'));
          const wantStorageFmtRaw = pipeObj.storageTexFormats?.get(`${g}:${slot}`) || null;
          const STORAGE_REINTERP_FMTS = new Set([
            'rgba8unorm', 'rgba8snorm', 'rgba8uint', 'rgba8sint',
            'rgba16uint', 'rgba16sint', 'rgba16float',
            'r32uint', 'r32sint', 'r32float',
            'rg32uint', 'rg32sint', 'rg32float',
            'rgba32uint', 'rgba32sint', 'rgba32float',
          ]);
          const wantStorageFmt = (wantStorageFmtRaw && STORAGE_REINTERP_FMTS.has(wantStorageFmtRaw)) ? wantStorageFmtRaw : null;
          const needStorageFmtReinterp = Boolean(wantStorageFmt && img.format && wantStorageFmt !== img.format);
          const needFmtReinterp = needStorageFmtReinterp || (
            (isFloatImg && (wantUintTex || wantSintTex)) ||
            (isUintImg && (wantFloatTex || wantSintTex)) ||
            (isSintImg && (wantFloatTex || wantUintTex))
          );
          const needReinterp = img.sampleCount === 1 && (need2DOf3D || needFmtReinterp);
          if (needReinterp) {
            const suf = wantUintTex ? 'uint' : (wantSintTex ? 'sint' : 'float');
            const f = img.format;
            const reInfo = needStorageFmtReinterp
              ? {fmt: wantStorageFmt, bpp: webgpuFormatBytesPerPixel(wantStorageFmt)}
              : !needFmtReinterp
              ? {fmt: f, bpp: webgpuFormatBytesPerPixel(f)}
              : (f.startsWith('rgba8') || f.startsWith('bgra8')) ? {fmt: suf === 'float' ? 'rgba8unorm' : `rgba8${suf}`, bpp: 4}
              : f.startsWith('rg8') ? {fmt: suf === 'float' ? 'rg8unorm' : `rg8${suf}`, bpp: 2}
              : f.startsWith('r8') ? {fmt: suf === 'float' ? 'r8unorm' : `r8${suf}`, bpp: 1}
              : f.startsWith('rgba16') ? {fmt: `rgba16${suf}`, bpp: 8}
              : f.startsWith('rg16') ? {fmt: `rg16${suf}`, bpp: 4}
              : f.startsWith('r16') ? {fmt: `r16${suf}`, bpp: 2}
              : f.startsWith('rgba32') ? {fmt: `rgba32${suf}`, bpp: 16}
              : f.startsWith('rg32') ? {fmt: `rg32${suf}`, bpp: 8}
              : f.startsWith('r32') ? {fmt: `r32${suf}`, bpp: 4} : null;
            if (reInfo && (reInfo.fmt !== img.format || need2DOf3D)) {
              const bm = Math.min(baseMip, Math.max(0, (img.mipLevelCount || 1) - 1));
              const mipDepth = img.is3D ? Math.max(1, (img.arrayLayers || 1) >>> bm) : (img.arrayLayers || 1);
              const bl = Math.min(baseLayer, Math.max(0, mipDepth - 1));
              const dim = need2DOf3D ? wantDim : (img.is3D ? '3d' : (wantDim || (img.isCube ? 'cube' : (mipDepth > 1 ? '2d-array' : '2d'))));
              const layers = (dim === '2d') ? 1 : Math.max(1, mipDepth - bl);
              const w = Math.max(1, img.width >>> bm);
              const h = img.dimension === '1d' ? 1 : Math.max(1, img.height >>> bm);
              const bpr = (w * reInfo.bpp + 255) & ~255;
              const rk = `${reInfo.fmt}:${dim}:${bm}:${bl}:${layers}`;
              if (!img.reinterpMap) img.reinterpMap = new Map();
              let re = img.reinterpMap.get(rk);
              if (!re) {
                const canSt = reInfo.fmt === 'r32uint' || reInfo.fmt === 'r32sint' || reInfo.fmt === 'r32float'
                  || reInfo.fmt === 'rg32uint' || reInfo.fmt === 'rg32sint' || reInfo.fmt === 'rg32float'
                  || reInfo.fmt.startsWith('rgba8') || reInfo.fmt.startsWith('rgba16') || reInfo.fmt.startsWith('rgba32');
                const texDim = need2DOf3D ? '2d' : img.dimension;
                const tex = this.#device.createTexture({
                  dimension: texDim,
                  size: texDim === '1d' ? [w] : (layers > 1 || texDim === '3d' ? [w, h, layers] : [w, h]),
                  format: reInfo.fmt,
                  usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC
                    | (canSt ? GPUTextureUsage.STORAGE_BINDING : 0),
                });
                const buf = this.#device.createBuffer({
                  size: Math.max(256, bpr * h * layers),
                  usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
                });
                re = {tex, buf, view: tex.createView({dimension: dim})};
                img.reinterpMap.set(rk, re);
              }
              const copyEnc = this.#device.createCommandEncoder();
              copyEnc.copyTextureToBuffer(
                {texture: img.texture, mipLevel: bm, origin: [0, 0, bl]},
                {buffer: re.buf, bytesPerRow: bpr, rowsPerImage: h},
                [w, h, layers],
              );
              copyEnc.copyBufferToTexture(
                {buffer: re.buf, bytesPerRow: bpr, rowsPerImage: h},
                {texture: re.tex, mipLevel: 0, origin: [0, 0, 0]},
                [w, h, layers],
              );
              this.#device.queue.submit([copyEnc.finish()]);
              if (pipeObj.storageTexBindings?.has(`${g}:${slot}`)) {
                if (!this.#pendingReinterpWritebacks) this.#pendingReinterpWritebacks = [];
                this.#pendingReinterpWritebacks.push({re, img, bm, bl, w, h, layers, bpr});
              }
              view = re.view;
              tag = `IR${imgId}:${rk}`;
              const dv = dedupStorageView(g, slot, img, view, tag);
          addEntry(g, slot, dv.view, dv.tag);
            }
          }
          if (!view) {
          if (img.format && img.format.startsWith('depth') && img.format.includes('stencil') && pipeObj.uintTexBindings?.has(`${g}:${slot}`)) {
            const bl = Math.min(baseLayer, Math.max(0, (img.arrayLayers || 1) - 1));
            const sk = `ST:${wantDim || '2d'}:${baseMip}:${bl}:${img.sampleCount || 1}`;
            if (!img.subViews) img.subViews = new Map();
            view = img.subViews.get(sk);
            if (!view) {
              const srcTex = img.msaaLayerTextures ? img.msaaLayerTextures[Math.min(bl, img.msaaLayerTextures.length - 1)] : img.texture;
              const vdesc = {aspect: 'stencil-only', baseMipLevel: baseMip, baseArrayLayer: img.msaaLayerTextures ? 0 : bl};
              if (img.sampleCount === 1) {
                if (wantDim) vdesc.dimension = wantDim;
                if (wantDim === '2d' || (!wantDim && img.arrayLayers > 1)) vdesc.arrayLayerCount = 1;
              }
              view = srcTex.createView(vdesc);
              img.subViews.set(sk, view);
            }
            tag = `IS${imgId}:${sk}`;
          } else if (img.msaaLayerTextures) {
            const bl = Math.min(baseLayer, img.msaaLayerTextures.length - 1);
            if (img.format && img.format.startsWith('depth') && img.format.includes('stencil')) {
              const sk = `MD:${bl}`;
              if (!img.subViews) img.subViews = new Map();
              view = img.subViews.get(sk);
              if (!view) {
                view = img.msaaLayerTextures[bl].createView({aspect: 'depth-only'});
                img.subViews.set(sk, view);
              }
              tag = `IMD${imgId}:${bl}`;
            } else {
              view = this.#getRtView(img, 0, bl);
              tag = `IM${imgId}:${bl}`;
            }
          } else if (img.format && img.format.startsWith('depth') && img.sampleCount === 1) {
            if (wantDepthTex) {
              const needDimSub = wantDim && (
                (wantDim === '2d-array' && (img.isCube || img.arrayLayers === 1)) ||
                (wantDim === '2d' && (img.isCube || img.arrayLayers > 1)) ||
                (wantDim === 'cube-array' && (img.arrayLayers || 1) >= 6) ||
                (wantDim === 'cube' && !img.isCube && (img.arrayLayers || 1) >= 6)
              );
              const hasLayerSub = !img.is3D && layerCount > 0 && layerCount < (img.arrayLayers || 1);
              const needRangeSub = baseMip > 0 || baseLayer > 0 || (mipCount > 0 && mipCount < (img.mipLevelCount || 1)) || hasLayerSub;
              if (needDimSub || needRangeSub) {
                const bm = Math.min(baseMip, Math.max(0, (img.mipLevelCount || 1) - 1));
                const maxMc = Math.max(1, (img.mipLevelCount || 1) - bm);
                const mc = mipCount > 0 ? Math.min(mipCount, maxMc) : undefined;
                const bl = Math.min(baseLayer, Math.max(0, (img.arrayLayers || 1) - 1));
                const dim = wantDim || (img.isCube ? 'cube' : (img.arrayLayers > 1 ? '2d-array' : '2d'));
                const lc = dim === '2d' ? 1 : (layerCount > 0 ? Math.min(layerCount, Math.max(1, (img.arrayLayers || 1) - bl)) : undefined);
                const sk = `D:${dim}:${bm}:${mc || 0}:${bl}:${lc || 0}`;
                if (!img.subViews) img.subViews = new Map();
                view = img.subViews.get(sk);
                if (!view) {
                  const vdesc = {dimension: dim, baseMipLevel: bm, baseArrayLayer: bl};
                  if (mc !== undefined) vdesc.mipLevelCount = mc;
                  if (lc !== undefined) vdesc.arrayLayerCount = lc;
                  if (img.format.includes('stencil')) vdesc.aspect = 'depth-only';
                  view = img.texture.createView(vdesc);
                  img.subViews.set(sk, view);
                }
                tag = `ID${imgId}:${sk}`;
              } else {
                view = img.sampleView || img.view;
                tag = `ID${imgId}`;
              }
            } else {
              view = this.#getFilterableDepthView(img, wantDim);
              tag = `IFD${imgId}:${wantDim || ''}`;
            }
          } else if (wantSrgb || wantLinear || baseMip > 0 || baseLayer > 0 || (mipCount > 0 && mipCount < (img.mipLevelCount || 1)) || (!img.is3D && layerCount > 0 && layerCount < (img.arrayLayers || 1)) || (pipeObj.storageTexBindings?.has(`${g}:${slot}`) && (img.mipLevelCount || 1) > 1) || (wantDim && !img.is3D && ((wantDim === '2d-array' && (img.isCube || img.arrayLayers === 1)) || (wantDim === '2d' && (img.isCube || img.arrayLayers > 1)) || (wantDim === 'cube-array' && (img.arrayLayers || 1) >= 6) || (wantDim === 'cube' && !img.isCube && (img.arrayLayers || 1) >= 6)))) {
            const bm = Math.min(baseMip, Math.max(0, (img.mipLevelCount || 1) - 1));
            const maxMc = Math.max(1, (img.mipLevelCount || 1) - bm);
            const isStorageTex = Boolean(pipeObj.storageTexBindings?.has(`${g}:${slot}`));
            const mc = isStorageTex ? 1 : (mipCount > 0 ? Math.min(mipCount, maxMc) : undefined);
            const bl = Math.min(baseLayer, Math.max(0, (img.arrayLayers || 1) - 1));
            const dim = img.is3D ? '3d' : (wantDim || (img.isCube ? 'cube' : (img.arrayLayers > 1 ? '2d-array' : '2d')));
            const lc = dim === '2d' ? 1 : (!img.is3D && layerCount > 0 ? Math.min(layerCount, Math.max(1, (img.arrayLayers || 1) - bl)) : undefined);
            const fmt = wantSrgb ? `${img.format}-srgb` : (wantLinear ? img.format.replace(/-srgb$/, '') : undefined);
            const sk = `${dim}:${bm}:${mc || 0}:${bl}:${lc || 0}:${fmt || ''}`;
            if (!img.subViews) img.subViews = new Map();
            view = img.subViews.get(sk);
            if (!view) {
              const vdesc = {dimension: dim, baseMipLevel: bm, baseArrayLayer: bl};
              if (mc !== undefined) vdesc.mipLevelCount = mc;
              if (lc !== undefined) vdesc.arrayLayerCount = lc;
              if (fmt) {
                vdesc.format = fmt;
                if (fmt.endsWith('-srgb')) {
                  vdesc.usage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST;
                }
              }
              view = img.texture.createView(vdesc);
              img.subViews.set(sk, view);
            }
            tag = `I${imgId}:${sk}`;
          } else {
            view = img.sampleView || img.view;
          }
          const dv = dedupStorageView(g, slot, img, view, tag);
          addEntry(g, slot, dv.view, dv.tag);
          }
        }
        const getSamp = (grpIdx, slotIdx) => {
          if (pipeObj.cmpSampBindings?.has(`${grpIdx}:${slotIdx}`)) {
            if (!samp._cmpSampler) samp._cmpSampler = this.#device.createSampler({compare: 'less-equal'});
            return {res: samp._cmpSampler, tag: `SC${sampId}`};
          }
          return {res: samp, tag: `S${sampId}`};
        };
        if (samp && (!strict || k === 'sampler')) {
          const s = getSamp(g, slot);
          addEntry(g, slot, s.res, s.tag);
        }
        if (img && samp && img.sampleCount === 1 && used) {
          if (used.get(`${g}:${slot + 512}`) === 'sampler') {
            const s = getSamp(g, slot + 512);
            addEntry(g, slot + 512, s.res, s.tag);
          } else if (used.get(`${g}:${slot + 256}`) === 'sampler') {
            const s = getSamp(g, slot + 256);
            addEntry(g, slot + 256, s.res, s.tag);
          } else if (used.get(`${g}:${slot + 1}`) === 'sampler') {
            const s = getSamp(g, slot + 1);
            addEntry(g, slot + 1, s.res, s.tag);
          }
        }
        continue;
      }
      const bKind = used?.get(`${g}:${slot}`);
      if (strict && !bKind) continue;
      if (b._tboDstGpu) {
        const srcBuf = this.#buffers.get(b.bufId);
        if (srcBuf) srcBuf.boundInBg = true;
        addEntry(g, slot, {buffer: b._tboDstGpu, offset: 0, size: b._tboDstSize}, `TBO${b.bufId}:${b._tboTag}`);
        continue;
      }
      if (b.bufId) {
        const buf = this.#buffers.get(b.bufId);
        if (buf) {
          const off = Number(b.offset || 0);
          const avail = Math.max(0, (buf.gpuSize ?? buf.size) - off);
          const req = Number(b.range || 0);
          const alignedReq = req > 0 ? Math.min(avail, (req + 15) & ~15) : avail;
          const maxUniform = this.#device.limits?.maxUniformBufferBindingSize || 65536;
          const isAliasedStorage = Boolean(bKind === 'storage' && multiStorageBufs && multiStorageBufs.has(b.bufId));
          const isArrayLenStorage = Boolean(bKind === 'storage' && pipeObj.arrayLenStorageBindings?.has(`${g}:${slot}`));
          let sz;
          if (isArrayLenStorage) {
            const trueSize = (req > 0 && req < 0xFFFFFFFF) ? req : Math.max(4, (buf.origSize ?? buf.size) - off);
            sz = Math.min(avail, (trueSize + 3) & ~3);
          } else {
            const minSz = isAliasedStorage ? Math.min(avail, 16) : Math.min(avail, 65536);
            sz = Math.max(alignedReq, minSz);
          }
          if (bKind === 'uniform') sz = Math.min(sz, maxUniform);
          sz = Math.min(sz, avail);
          if (sz > 0) {
            buf.boundInBg = true; buf.encGen = this.#encGen;
            addEntry(g, slot, {buffer: buf.gpu, offset: off, size: sz}, `B${b.bufId}:${off}:${sz}`);
            if (pipeObj.fsWritesStorage && bKind === 'storage') {
              const rOff = off & ~3;
              const rAvail = Math.max(0, buf.size - rOff);
              const rLen = Math.min(req > 0 ? req : rAvail, rAvail, 4 * 1024 * 1024);
              if (rLen > 0) {
                buf.gpuWritten = true;
                buf.lastCpuStart = 0; buf.lastCpuEnd = 0;
                this.#pendingFsStorageReads.set(`${b.bufId}:${rOff}`, {bufId: b.bufId, off: rOff, len: rLen});
              }
            }
          }
        }
      } else if (b.imgId) {
        const img = this.#images.get(b.imgId);
        if (img) {
          img.boundInBg = true;
          const isStorageTex = Boolean(pipeObj.storageTexBindings?.has(`${g}:${slot}`));
          const wantDim = pipeObj.texDims?.get(`${g}:${slot}`);
          if (img.is3D && wantDim === '2d' && img.sampleCount === 1) {
            const w = Math.max(1, img.width), h = Math.max(1, img.height);
            const bpp = webgpuFormatBytesPerPixel(img.format);
            const bpr = (w * bpp + 255) & ~255;
            const rk = `2dof3d:${img.format}:0:0`;
            if (!img.reinterpMap) img.reinterpMap = new Map();
            let re = img.reinterpMap.get(rk);
            if (!re) {
              const canSt = img.format === 'r32uint' || img.format === 'r32sint' || img.format === 'r32float'
                || img.format === 'rg32uint' || img.format === 'rg32sint' || img.format === 'rg32float'
                || img.format.startsWith('rgba8') || img.format.startsWith('rgba16') || img.format.startsWith('rgba32');
              const tex = this.#device.createTexture({
                dimension: '2d',
                size: [w, h],
                format: img.format,
                usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC
                  | (canSt ? GPUTextureUsage.STORAGE_BINDING : 0),
              });
              const buf = this.#device.createBuffer({size: Math.max(256, bpr * h), usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST});
              re = {tex, buf, view: tex.createView({dimension: '2d'})};
              img.reinterpMap.set(rk, re);
            }
            const copyEnc = this.#device.createCommandEncoder();
            copyEnc.copyTextureToBuffer({texture: img.texture, mipLevel: 0, origin: [0, 0, 0]}, {buffer: re.buf, bytesPerRow: bpr, rowsPerImage: h}, [w, h, 1]);
            copyEnc.copyBufferToTexture({buffer: re.buf, bytesPerRow: bpr, rowsPerImage: h}, {texture: re.tex, mipLevel: 0, origin: [0, 0, 0]}, [w, h, 1]);
            this.#device.queue.submit([copyEnc.finish()]);
            if (isStorageTex) this.#pendingReinterpWritebacks.push({re, img, bm: 0, bl: 0, w, h, layers: 1, bpr});
            addEntry(g, slot, re.view, `I${b.imgId}:${rk}`);
          } else if (isStorageTex && (img.mipLevelCount || 1) > 1) {
            const dim = img.is3D ? '3d' : (img.arrayLayers > 1 ? '2d-array' : '2d');
            const sk = `st:${dim}:0:1:0`;
            if (!img.subViews) img.subViews = new Map();
            let sv = img.subViews.get(sk);
            if (!sv) {
              sv = img.texture.createView({dimension: dim, baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, ...(dim === '2d' ? {arrayLayerCount: 1} : {})});
              img.subViews.set(sk, sv);
            }
            addEntry(g, slot, sv, `I${b.imgId}:${sk}`);
          } else {
            addEntry(g, slot, img.sampleView || img.view, `I${b.imgId}`);
          }
        }
      } else if (b.samplerId) {
        const samp = this.#samplers.get(b.samplerId);
        if (samp) addEntry(g, slot, samp, `S${b.samplerId}`);
      }
    }
    let maxActiveGroup = -1;
    for (let i = 0; i < activeGroups.length; ++i) {
      if (activeGroups[i] > maxActiveGroup) maxActiveGroup = activeGroups[i];
    }
    for (let g = 0; g < maxActiveGroup; ++g) {
      if (this.#bgGroupPool[g] && this.#bgGroupPool[g].active) continue;
      const emptyKey = `${pipeObj.gen ?? pipeObj.id}|E${g}`;
      let bg = this.#bindGroupCache.get(emptyKey);
      if (!bg) {
        try {
          bg = this.#device.createBindGroup({layout: pipeObj.pipeline.getBindGroupLayout(g), entries: []});
          if (this.#bindGroupCache.size > 512) this.#bindGroupCache.clear();
          this.#bindGroupCache.set(emptyKey, bg);
        } catch {
          continue;
        }
      }
      if (this.#passBindGroups[g] !== bg) {
        pass.setBindGroup(g, bg);
        this.#passBindGroups[g] = bg;
      }
    }
    for (let i = 0; i < activeGroups.length; ++i) {
      const g = activeGroups[i];
      const grp = this.#bgGroupPool[g];
      grp.active = false;
      if (grp.entries.length === 0) continue;
      let bg = this.#bindGroupCache.get(grp.key);
      if (!bg) {
        try {
          bg = this.#device.createBindGroup({layout: pipeObj.pipeline.getBindGroupLayout(g), entries: grp.entries});
          if (this.#bindGroupCache.size > 512) this.#bindGroupCache.clear();
          this.#bindGroupCache.set(grp.key, bg);
        } catch {
          continue;
        }
      }
      if (this.#passBindGroups[g] !== bg) {
        pass.setBindGroup(g, bg);
        this.#passBindGroups[g] = bg;
      }
    }
  }

  #getWireframeIndexBuffer(vertexCount) {
    const nTris = Math.floor(vertexCount / 3);
    if (!this.#wireIb || this.#wireIbMaxVerts < nTris * 3) {
      if (this.#wireIb) this.#wireIb.destroy();
      const capTris = Math.max(nTris, 64);
      const idx = new Uint32Array(capTris * 6);
      for (let t = 0; t < capTris; ++t) {
        const v = t * 3;
        idx[t * 6 + 0] = v + 0; idx[t * 6 + 1] = v + 1;
        idx[t * 6 + 2] = v + 1; idx[t * 6 + 3] = v + 2;
        idx[t * 6 + 4] = v + 2; idx[t * 6 + 5] = v + 0;
      }
      this.#wireIb = this.#device.createBuffer({
        size: idx.byteLength,
        usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
      });
      this.#device.queue.writeBuffer(this.#wireIb, 0, idx);
      this.#wireIbMaxVerts = capTris * 3;
    }
    return this.#wireIb;
  }

  #getTriangleFanIndexBuffer(vertexCount) {
    if (!this.#fanIb || this.#fanIbMaxVerts < vertexCount) {
      if (this.#fanIb) this.#fanIb.destroy();
      const cap = Math.max(vertexCount, 64);
      const idx = new Uint32Array((cap - 2) * 3);
      for (let i = 0; i < cap - 2; ++i) {
        // Vulkan §22.1.7: TRIANGLE_FAN FIRST_VERTEX provoking vertex is v_{i+1}; cyclic
        // rotation (i+1, i+2, 0) preserves winding while matching WebGPU's first-vertex flat shading.
        idx[i * 3 + 0] = i + 1;
        idx[i * 3 + 1] = i + 2;
        idx[i * 3 + 2] = 0;
      }
      this.#fanIb = this.#device.createBuffer({
        size: idx.byteLength,
        usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
      });
      this.#device.queue.writeBuffer(this.#fanIb, 0, idx);
      this.#fanIbMaxVerts = cap;
    }
    return this.#fanIb;
  }

  #bindVertexBuffer(slot, b, off, vm = null) {
    if (!b) return;
    off += (vm?.attrBaseOffset || 0);
    const origStride = vm?.stride || 0;
    const paddedStride = (origStride > 0 && (origStride & 3) !== 0) ? ((origStride + 3) & ~3) : origStride;
    if (paddedStride !== origStride && b.shadow && off < b.shadow.byteLength) {
      const avail = b.shadow.byteLength - off;
      const vCount = Math.min(65536, Math.max(1, Math.floor((avail + origStride - 1) / origStride)));
      const alignedLen = Math.max(4, (vCount * paddedStride + 3) & ~3);
      if (!this.#unalignedVbGpu || this.#unalignedVbPos + alignedLen > this.#unalignedVbSize) {
        if (this.#unalignedVbGpu) {
          const old = this.#unalignedVbGpu;
          if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
            this.#device.queue.onSubmittedWorkDone().then(() => old.destroy());
          } else {
            old.destroy();
          }
        }
        this.#unalignedVbSize = Math.max(262144, alignedLen);
        this.#unalignedVbGpu = this.#device.createBuffer({
          size: this.#unalignedVbSize,
          usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
        });
        this.#unalignedVbPos = 0;
      }
      const pos = this.#unalignedVbPos;
      this.#unalignedVbPos += alignedLen;
      const tmp = new Uint8Array(alignedLen);
      const src = b.shadow;
      const maxEnd = src.byteLength;
      for (let v = 0; v < vCount; ++v) {
        const s0 = off + v * origStride;
        const d0 = v * paddedStride;
        const n = Math.min(origStride, maxEnd - s0);
        if (n <= 0) break;
        tmp.set(src.subarray(s0, s0 + n), d0);
      }
      this.#device.queue.writeBuffer(this.#unalignedVbGpu, pos, tmp);
      this.#activePass.setVertexBuffer(slot, this.#unalignedVbGpu, pos);
      return;
    }
    if ((off & 3) !== 0 && b.shadow && off < b.shadow.byteLength) {
      const avail = b.shadow.byteLength - off;
      const alignedLen = Math.max(4, (avail + 3) & ~3);
      if (!this.#unalignedVbGpu || this.#unalignedVbPos + alignedLen > this.#unalignedVbSize) {
        if (this.#unalignedVbGpu) {
          const old = this.#unalignedVbGpu;
          if (typeof this.#device.queue.onSubmittedWorkDone === 'function') {
            this.#device.queue.onSubmittedWorkDone().then(() => old.destroy());
          } else {
            old.destroy();
          }
        }
        this.#unalignedVbSize = Math.max(262144, alignedLen);
        this.#unalignedVbGpu = this.#device.createBuffer({
          size: this.#unalignedVbSize,
          usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
        });
        this.#unalignedVbPos = 0;
      }
      const pos = this.#unalignedVbPos;
      this.#unalignedVbPos += alignedLen;
      const tmp = new Uint8Array(alignedLen);
      tmp.set(b.shadow.subarray(off, off + avail), 0);
      this.#device.queue.writeBuffer(this.#unalignedVbGpu, pos, tmp);
      this.#activePass.setVertexBuffer(slot, this.#unalignedVbGpu, pos);
      return;
    }
    b.encGen = this.#encGen;
    this.#activePass.setVertexBuffer(slot, b.gpu, off - (off & 3));
  }

  #attachDrawParams(bindings, firstInstance, vertexOffset, instIdxOverride = 0) {
    if (!this.#drawParamsBufId) {
      const id = 0x7ffffffd;
      this.createBuffer(id, 64 * 256);
      this.#drawParamsBufId = id;
    }
    const slot = (this.#drawParamsSlot++) & 63;
    const off = slot * 256;
    const u32 = new Uint32Array([firstInstance >>> 0, vertexOffset >>> 0, 0, instIdxOverride >>> 0]);
    const b = this.#buffers.get(this.#drawParamsBufId);
    if (b) {
      this.#device.queue.writeBuffer(b.gpu, off, u32);
      b.encGen = this.#encGen;
    }
    return [...(bindings || []), {binding: 253, bufId: this.#drawParamsBufId, offset: off, range: 16}];
  }

  #prepareTexelBufferUnpacks(enc, bindings, reopenPassPipeObj = null) {
    if (!enc || !bindings?.length) return bindings;
    const tasks = [];
    for (let i = 0; i < bindings.length; ++i) {
      const b = bindings[i];
      if (!b || !b.bufId || ((b.binding >>> 0) & 0x80000000) !== 0) continue;
      const rawOff = Number(b.offset || 0);
      const tboFmt = Math.floor(rawOff / 0x100000000000) & 0xff;
      if (!tboFmt) continue;
      const byteOff = rawOff % 0x100000000000;
      const srcBuf = this.#buffers.get(b.bufId);
      if (!srcBuf) continue;
      const elemBytes = (
        (tboFmt === 9 || tboFmt === 10 || tboFmt === 13 || tboFmt === 14) ? 1 :
        (tboFmt === 16 || tboFmt === 17 || tboFmt === 20 || tboFmt === 21 ||
         tboFmt === 70 || tboFmt === 71 || tboFmt === 74 || tboFmt === 75 || tboFmt === 76) ? 2 :
        (tboFmt === 37 || tboFmt === 38 || tboFmt === 41 || tboFmt === 42 || tboFmt === 44 ||
         tboFmt === 64 || tboFmt === 68 ||
         tboFmt === 77 || tboFmt === 78 || tboFmt === 81 || tboFmt === 82 || tboFmt === 83 ||
         tboFmt === 98 || tboFmt === 99 || tboFmt === 100) ? 4 :
        (tboFmt === 91 || tboFmt === 92 || tboFmt === 95 || tboFmt === 96 || tboFmt === 97 ||
         tboFmt === 101 || tboFmt === 102 || tboFmt === 103) ? 8 : 0
      );
      if (!elemBytes) continue;
      const maxAvail = Math.max(0, (srcBuf.origSize ?? srcBuf.size) - byteOff);
      const reqRange = Number(b.range || 0);
      const byteRange = (reqRange > 0 && reqRange < 0xFFFFFFFFFFFF) ? Math.min(reqRange, maxAvail) : maxAvail;
      const numTexels = Math.max(1, Math.floor(byteRange / elemBytes));
      tasks.push({idx: i, b, srcBuf, tboFmt, byteOff, numTexels});
    }
    if (tasks.length === 0) return bindings;
    if (!this.#tboUnpackPipe) {
      const wgsl = `
        struct Params { byteOff: u32, numTexels: u32, fmt: u32, pad: u32 };
        @group(0) @binding(0) var<storage, read> src: array<u32>;
        @group(0) @binding(1) var<storage, read_write> dst: array<vec4<u32>>;
        @group(0) @binding(2) var<uniform> p: Params;
        fn rd_u8(bp: u32) -> u32 {
          let w = src[bp >> 2u];
          return (w >> ((bp & 3u) * 8u)) & 0xffu;
        }
        fn rd_i8(bp: u32) -> i32 {
          let v = i32(rd_u8(bp));
          return select(v, v - 256, v >= 128);
        }
        fn rd_u16(bp: u32) -> u32 {
          return rd_u8(bp) | (rd_u8(bp + 1u) << 8u);
        }
        fn rd_i16(bp: u32) -> i32 {
          let v = i32(rd_u16(bp));
          return select(v, v - 65536, v >= 32768);
        }
        fn rd_u32(bp: u32) -> u32 {
          if ((bp & 3u) == 0u) { return src[bp >> 2u]; }
          return rd_u16(bp) | (rd_u16(bp + 2u) << 16u);
        }
        fn f2u(x: f32) -> u32 { return bitcast<u32>(x); }
        fn un8(bp: u32) -> u32 { return f2u(f32(rd_u8(bp)) / 255.0); }
        fn sn8(bp: u32) -> u32 { return f2u(max(f32(rd_i8(bp)) / 127.0, -1.0)); }
        fn un16(bp: u32) -> u32 { return f2u(f32(rd_u16(bp)) / 65535.0); }
        fn sn16(bp: u32) -> u32 { return f2u(max(f32(rd_i16(bp)) / 32767.0, -1.0)); }
        fn f16u(bp: u32) -> u32 { return f2u(unpack2x16float(rd_u16(bp)).x); }
        @compute @workgroup_size(64)
        fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
          let i = gid.x;
          if (i >= p.numTexels) { return; }
          let f = p.fmt;
          let oneF = 0x3f800000u;
          var r = vec4<u32>(0u, 0u, 0u, 1u);
          if (f == 98u || f == 99u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(rd_u32(bp), 0u, 0u, 1u); }
          else if (f == 100u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(rd_u32(bp), 0u, 0u, oneF); }
          else if (f == 101u || f == 102u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(rd_u32(bp), rd_u32(bp + 4u), 0u, 1u); }
          else if (f == 103u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(rd_u32(bp), rd_u32(bp + 4u), 0u, oneF); }
          else if (f == 9u) { let bp = p.byteOff + i; r = vec4<u32>(un8(bp), 0u, 0u, oneF); }
          else if (f == 10u) { let bp = p.byteOff + i; r = vec4<u32>(sn8(bp), 0u, 0u, oneF); }
          else if (f == 13u) { let bp = p.byteOff + i; r = vec4<u32>(rd_u8(bp), 0u, 0u, 1u); }
          else if (f == 14u) { let bp = p.byteOff + i; r = vec4<u32>(bitcast<u32>(rd_i8(bp)), 0u, 0u, 1u); }
          else if (f == 16u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(un8(bp), un8(bp + 1u), 0u, oneF); }
          else if (f == 17u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(sn8(bp), sn8(bp + 1u), 0u, oneF); }
          else if (f == 20u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(rd_u8(bp), rd_u8(bp + 1u), 0u, 1u); }
          else if (f == 21u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(bitcast<u32>(rd_i8(bp)), bitcast<u32>(rd_i8(bp + 1u)), 0u, 1u); }
          else if (f == 37u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(un8(bp), un8(bp + 1u), un8(bp + 2u), un8(bp + 3u)); }
          else if (f == 38u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(sn8(bp), sn8(bp + 1u), sn8(bp + 2u), sn8(bp + 3u)); }
          else if (f == 41u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(rd_u8(bp), rd_u8(bp + 1u), rd_u8(bp + 2u), rd_u8(bp + 3u)); }
          else if (f == 42u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(bitcast<u32>(rd_i8(bp)), bitcast<u32>(rd_i8(bp + 1u)), bitcast<u32>(rd_i8(bp + 2u)), bitcast<u32>(rd_i8(bp + 3u))); }
          else if (f == 44u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(un8(bp + 2u), un8(bp + 1u), un8(bp), un8(bp + 3u)); }
          else if (f == 64u) {
            let w = rd_u32(p.byteOff + i * 4u);
            r = vec4<u32>(f2u(f32(w & 1023u) / 1023.0), f2u(f32((w >> 10u) & 1023u) / 1023.0), f2u(f32((w >> 20u) & 1023u) / 1023.0), f2u(f32((w >> 30u) & 3u) / 3.0));
          } else if (f == 68u) {
            let w = rd_u32(p.byteOff + i * 4u);
            r = vec4<u32>(w & 1023u, (w >> 10u) & 1023u, (w >> 20u) & 1023u, (w >> 30u) & 3u);
          } else if (f == 70u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(un16(bp), 0u, 0u, oneF); }
          else if (f == 71u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(sn16(bp), 0u, 0u, oneF); }
          else if (f == 74u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(rd_u16(bp), 0u, 0u, 1u); }
          else if (f == 75u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(bitcast<u32>(rd_i16(bp)), 0u, 0u, 1u); }
          else if (f == 76u) { let bp = p.byteOff + i * 2u; r = vec4<u32>(f16u(bp), 0u, 0u, oneF); }
          else if (f == 77u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(un16(bp), un16(bp + 2u), 0u, oneF); }
          else if (f == 78u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(sn16(bp), sn16(bp + 2u), 0u, oneF); }
          else if (f == 81u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(rd_u16(bp), rd_u16(bp + 2u), 0u, 1u); }
          else if (f == 82u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(bitcast<u32>(rd_i16(bp)), bitcast<u32>(rd_i16(bp + 2u)), 0u, 1u); }
          else if (f == 83u) { let bp = p.byteOff + i * 4u; r = vec4<u32>(f16u(bp), f16u(bp + 2u), 0u, oneF); }
          else if (f == 91u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(un16(bp), un16(bp + 2u), un16(bp + 4u), un16(bp + 6u)); }
          else if (f == 92u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(sn16(bp), sn16(bp + 2u), sn16(bp + 4u), sn16(bp + 6u)); }
          else if (f == 95u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(rd_u16(bp), rd_u16(bp + 2u), rd_u16(bp + 4u), rd_u16(bp + 6u)); }
          else if (f == 96u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(bitcast<u32>(rd_i16(bp)), bitcast<u32>(rd_i16(bp + 2u)), bitcast<u32>(rd_i16(bp + 4u)), bitcast<u32>(rd_i16(bp + 6u))); }
          else if (f == 97u) { let bp = p.byteOff + i * 8u; r = vec4<u32>(f16u(bp), f16u(bp + 2u), f16u(bp + 4u), f16u(bp + 6u)); }
          dst[i] = r;
        }`;
      const mod = this.#device.createShaderModule({code: wgsl});
      this.#tboUnpackPipe = this.#device.createComputePipeline({layout: 'auto', compute: {module: mod, entryPoint: 'main'}});
    }
    const pausedPass = Boolean(reopenPassPipeObj && this.#activePass && this.#activeRpLoadDesc);
    if (pausedPass) this.#activePass.end();
    const out = bindings.slice();
    const cpass = enc.beginComputePass();
    cpass.setPipeline(this.#tboUnpackPipe);
    for (const t of tasks) {
      const dstSize = Math.max(16, t.numTexels * 16);
      const key = `${t.tboFmt}:${t.byteOff}:${dstSize}`;
      if (!t.srcBuf._tboUnpacks) t.srcBuf._tboUnpacks = new Map();
      let entry = t.srcBuf._tboUnpacks.get(key);
      if (!entry) {
        const gpu = this.#device.createBuffer({
          size: dstSize,
          usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
        });
        entry = {gpu, size: dstSize, tag: key};
        t.srcBuf._tboUnpacks.set(key, entry);
      }
      const uBuf = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
      this.#device.queue.writeBuffer(uBuf, 0, new Uint32Array([t.byteOff >>> 0, t.numTexels >>> 0, t.tboFmt >>> 0, 0]));
      const bg = this.#device.createBindGroup({
        layout: this.#tboUnpackPipe.getBindGroupLayout(0),
        entries: [
          {binding: 0, resource: {buffer: t.srcBuf.gpu}},
          {binding: 1, resource: {buffer: entry.gpu}},
          {binding: 2, resource: {buffer: uBuf}},
        ],
      });
      cpass.setBindGroup(0, bg);
      cpass.dispatchWorkgroups(Math.ceil(t.numTexels / 64), 1, 1);
      out[t.idx] = {...t.b, _tboDstGpu: entry.gpu, _tboDstSize: dstSize, _tboTag: key, offset: 0, range: dstSize};
    }
    cpass.end();
    if (pausedPass) {
      this.#activePass = this.#activeEnc.beginRenderPass(this.#activeRpLoadDesc);
      this.#activePass.setPipeline(reopenPassPipeObj.pipeline);
      this.#passPipeline = reopenPassPipeObj.pipeline;
      this.#passBindGroups.length = 0;
      if (this.#pendingViewport) this.#applyViewport(this.#pendingViewport);
      if (this.#pendingScissor) this.#applyScissor(this.#pendingScissor);
      if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
        this.#activePass.setStencilReference(this.#pendingStencilRef);
      }
      if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
        const bc = this.#pendingBlendConst;
        this.#activePass.setBlendConstant(reopenPassPipeObj.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
      }
    }
    return out;
  }

  #prepareInputAttachmentCopies(pipeObj, bindings) {
    if (!this.#activePass || !this.#activeEnc || !this.#activeRpLoadDesc ||
        (this.#activeColorImgIds.size === 0 && !this.#activeDepthImg) || !bindings?.length) return;
    const used = pipeObj.usedBindings;
    const strict = Boolean(pipeObj.strictBindings);
    const needed = [];
    for (const b of bindings) {
      const rawB = b.binding >>> 0;
      if ((rawB & 0x80000000) === 0) continue;
      const g = (b.group ?? ((rawB >>> 16) & 0x7fff)) >>> 0;
      const slot = rawB & 0xffff;
      if (strict && used?.get(`${g}:${slot}`) !== 'texture') continue;
      const imgId = Number(b.offset || 0) >>> 0;
      const isActiveColor = this.#activeColorImgIds.has(imgId);
      const isActiveDepth = Boolean(this.#activeDepthImg && imgId === this.#activeDepthImg.id);
      if (!imgId || (!isActiveColor && !isActiveDepth)) continue;
      const img = this.#images.get(imgId);
      if (!img) continue;
      const isDepthFmt = img.format.startsWith('depth') || img.format === 'stencil8';
      if ((img.sampleCount || 1) > 1 && isDepthFmt) continue;
      if (!needed.some(x => x.id === imgId)) needed.push(img);
    }
    if (needed.length === 0) return;
    if (!this.#inputAttachmentCopies) this.#inputAttachmentCopies = new Map();
    this.#activePass.end();
    for (const img of needed) {
      const sc = img.sampleCount || 1;
      const isDepthFmt = img.format.startsWith('depth') || img.format === 'stencil8';
      const hasDepthStencil = img.format === 'depth24plus-stencil8' || img.format === 'depth32float-stencil8';
      if (!img._inCopyTex || img._inCopyKey !== `${img.width}x${img.height}:${img.format}:${sc}`) {
        if (img._inCopyTex) img._inCopyTex.destroy();
        img._inCopyTex = this.#device.createTexture({
          size: [img.width, img.height],
          format: img.format,
          sampleCount: sc,
          usage: sc > 1
            ? (GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING)
            : (GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING),
        });
        img._inCopyView = img._inCopyTex.createView();
        img._inCopyDepthView = hasDepthStencil ? img._inCopyTex.createView({aspect: 'depth-only'})
          : (isDepthFmt && img.format !== 'stencil8' ? img._inCopyView : null);
        img._inCopyStencilView = hasDepthStencil ? img._inCopyTex.createView({aspect: 'stencil-only'})
          : (img.format === 'stencil8' ? img._inCopyView : null);
        img._inCopyKey = `${img.width}x${img.height}:${img.format}:${sc}`;
      }
      if (sc > 1) {
        const isU = img.format.endsWith('uint'), isI = img.format.endsWith('sint');
        const scTy = isU ? 'u32' : isI ? 'i32' : 'f32';
        const msKey = `ms2ms:${img.format}:${img.format}:${sc}`;
        let pipe = this.#blitPipelines.get(msKey);
        if (!pipe) {
          const wgsl = `
            @group(0) @binding(0) var t: texture_multisampled_2d<${scTy}>;
            @group(0) @binding(1) var<uniform> off: vec4<i32>;
            @vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
              var p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
              return vec4<f32>(p[vi], 0.0, 1.0);
            }
            @fragment fn fs(@builtin(position) pos: vec4<f32>, @builtin(sample_index) si: u32) -> @location(0) vec4<${scTy}> {
              let c = vec2<i32>(i32(pos.x) + off.x, i32(pos.y) + off.y);
              return textureLoad(t, c, i32(si));
            }`;
          const mod = this.#device.createShaderModule({code: wgsl});
          pipe = this.#device.createRenderPipeline({
            layout: 'auto',
            vertex: {module: mod, entryPoint: 'vs'},
            fragment: {module: mod, entryPoint: 'fs', targets: [{format: img.format}]},
            primitive: {topology: 'triangle-list'},
            multisample: {count: sc},
          });
          this.#blitPipelines.set(msKey, pipe);
        }
        const offBuf = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
        this.#device.queue.writeBuffer(offBuf, 0, new Int32Array([0, 0, 0, 0]));
        const bg = this.#device.createBindGroup({
          layout: pipe.getBindGroupLayout(0),
          entries: [
            {binding: 0, resource: this.#getRtView(img, 0, 0)},
            {binding: 1, resource: {buffer: offBuf}},
          ],
        });
        const rpass = this.#activeEnc.beginRenderPass({
          colorAttachments: [{view: img._inCopyView, loadOp: 'clear', storeOp: 'store', clearValue: {r: 0, g: 0, b: 0, a: 0}}],
        });
        rpass.setViewport(0, 0, img.width, img.height, 0, 1);
        rpass.setPipeline(pipe);
        rpass.setBindGroup(0, bg);
        rpass.draw(3, 1, 0, 0);
        rpass.end();
      } else {
        this.#activeEnc.copyTextureToTexture(
          {texture: img.texture, mipLevel: 0, origin: [0, 0, 0]},
          {texture: img._inCopyTex, mipLevel: 0, origin: [0, 0, 0]},
          [img.width, img.height, 1],
        );
        if (isDepthFmt && img.format !== 'stencil8') {
          this.#getFilterableDepthView(img);
          this.#copyDepthToColor(img);
        }
      }
      this.#inputAttachmentCopies.set(img.id, img);
    }
    this.#activePass = this.#activeEnc.beginRenderPass(this.#activeRpLoadDesc);
    this.#activePass.setPipeline(pipeObj.pipeline);
    this.#passPipeline = pipeObj.pipeline;
    this.#passBindGroups.length = 0;
    if (this.#pendingViewport) this.#applyViewport(this.#pendingViewport);
    if (this.#pendingScissor) this.#applyScissor(this.#pendingScissor);
    if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
      this.#activePass.setStencilReference(this.#pendingStencilRef);
    }
    if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
      const bc = this.#pendingBlendConst;
      this.#activePass.setBlendConstant(pipeObj.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
    }
  }

  draw(pipeId, vertexCount, instanceCount = 1, firstVertex = 0, firstInstance = 0, vertexBufIds = [], bindings = []) {
    const p = this.#pipelines.get(pipeId);
    if (!p || !this.#activePass) return -22;
    if (p.cullAll) return 0;
    const pipeObj = this.#resolveGraphicsPipeline(p, null, bindings, vertexBufIds);
    if (this.#passPipeline !== pipeObj.pipeline) {
      this.#activePass.setPipeline(pipeObj.pipeline);
      this.#passPipeline = pipeObj.pipeline;
      this.#passBindGroups.length = 0;
    }
    if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
      const bc = this.#pendingBlendConst;
      this.#activePass.setBlendConstant(p.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
    }
    let drawBindings = bindings;
    if (p.hasDrawParams) {
      drawBindings = this.#attachDrawParams(drawBindings, firstInstance, firstVertex);
    }
    if (pipeObj.ptExpanded) {
      if (!this.#ptVpBuf) {
        const ptId = 0x7ffffffe;
        this.createBuffer(ptId, 64 * 256);
        this.#ptVpBuf = ptId;
      }
      const vpW = this.#pendingViewport ? Math.abs(this.#pendingViewport.w) : (this.#activePassWidth || 1);
      const vpH = this.#pendingViewport ? Math.abs(this.#pendingViewport.h) : (this.#activePassHeight || 1);
      const ptVc = typeof vertexCount === 'number' ? Math.max(1, vertexCount) : 1;
      const ptFi = typeof firstInstance === 'number' ? firstInstance : 0;
      const ptFv = typeof firstVertex === 'number' ? firstVertex : 0;
      const pb = this.#buffers.get(this.#ptVpBuf);
      const nInst = Math.max(1, instanceCount);
      for (let inst = 0; inst < nInst; ++inst) {
        const ptOff = ((this.#ptVpSlot++) & 63) * 256;
        const raw = new ArrayBuffer(32);
        new Float32Array(raw, 0, 4).set([vpW, vpH, this.#viewportYFlip ? -1.0 : 1.0, 0]);
        new Uint32Array(raw, 16, 4).set([(ptFi + inst) >>> 0, ptFv >>> 0, ptVc >>> 0, 0]);
        if (pb) { this.#device.queue.writeBuffer(pb.gpu, ptOff, raw); pb.encGen = this.#encGen; }
        let instBindings = bindings;
        if (p.hasDrawParams) instBindings = this.#attachDrawParams(instBindings, ptFi, ptFv, ptFi + inst);
        instBindings = [...(instBindings || []), {binding: ((3 << 16) | 31) >>> 0, bufId: this.#ptVpBuf, offset: ptOff, range: 32}];
        this.#bindGraphicsResources(this.#activePass, pipeObj, instBindings);
        for (let i = 0; i < vertexBufIds.length; ++i) {
          const vb = vertexBufIds[i];
          const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
          const baseOff = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
          const b = this.#buffers.get(id);
          if (!b) continue;
          const vm = p.vbMeta?.[i];
          let stepOff = 0;
          if (vm && vm.stepMode === 'instance') {
            const absInst = ptFi + inst;
            const idx = vm.divisor > 1 ? Math.floor(absInst / vm.divisor) : absInst;
            stepOff = idx * vm.stride;
          }
          this.#bindVertexBuffer(i, b, baseOff + stepOff, vm);
        }
        if (p.extraVbCopies?.length) {
          for (const ec of p.extraVbCopies) {
            const vb = vertexBufIds[ec.srcSlot];
            const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
            const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
            const b = this.#buffers.get(id);
            if (b) this.#bindVertexBuffer(ec.dstSlot, b, off + ec.extraOffset, p.vbMeta?.[ec.dstSlot]);
          }
        }
        this.#ensureOccQueryActive();
        this.#activePass.draw(6, vertexCount, 0, firstVertex);
      }
      return 0;
    }
    this.#prepareInputAttachmentCopies(pipeObj, drawBindings);
    drawBindings = this.#prepareTexelBufferUnpacks(this.#activeEnc, drawBindings, pipeObj);
    this.#bindGraphicsResources(this.#activePass, pipeObj, drawBindings);
    this.#ensureOccQueryActive();
    for (let i = 0; i < vertexBufIds.length; ++i) {
      const vb = vertexBufIds[i];
      const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
      const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
      const b = this.#buffers.get(id);
      if (b) this.#bindVertexBuffer(i, b, off, p.vbMeta?.[i]);
    }
    if (p.extraVbCopies?.length) {
      for (const ec of p.extraVbCopies) {
        const vb = vertexBufIds[ec.srcSlot];
        const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
        const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
        const b = this.#buffers.get(id);
        if (b) this.#bindVertexBuffer(ec.dstSlot, b, off + ec.extraOffset, p.vbMeta?.[ec.dstSlot]);
      }
    }
    if (p.flatLastMode && vertexCount >= ((p.flatLastMode === 'line-list' || p.flatLastMode === 'line-strip') ? 2 : 3)) {
      let expanded;
      if (p.flatLastMode === 'line-list') {
        const nSegs = Math.floor(vertexCount / 2);
        expanded = new Uint32Array(nSegs * 2);
        for (let s = 0; s < nSegs; ++s) {
          expanded[s * 2 + 0] = s * 2 + 1;
          expanded[s * 2 + 1] = s * 2 + 0;
        }
      } else if (p.flatLastMode === 'line-strip') {
        const nSegs = vertexCount - 1;
        expanded = new Uint32Array(nSegs * 2);
        for (let s = 0; s < nSegs; ++s) {
          expanded[s * 2 + 0] = s + 1;
          expanded[s * 2 + 1] = s;
        }
      } else if (p.flatLastMode === 'tri-list') {
        const nTris = Math.floor(vertexCount / 3);
        expanded = new Uint32Array(nTris * 3);
        for (let t = 0; t < nTris; ++t) {
          expanded[t * 3 + 0] = t * 3 + 2;
          expanded[t * 3 + 1] = t * 3 + 0;
          expanded[t * 3 + 2] = t * 3 + 1;
        }
      } else if (p.flatLastMode === 'tri-strip') {
        const nTris = vertexCount - 2;
        expanded = new Uint32Array(nTris * 3);
        for (let t = 0; t < nTris; ++t) {
          expanded[t * 3 + 0] = t + 2;
          expanded[t * 3 + 1] = (t & 1) ? (t + 1) : t;
          expanded[t * 3 + 2] = (t & 1) ? t : (t + 1);
        }
      } else {
        const nTris = vertexCount - 2;
        expanded = new Uint32Array(nTris * 3);
        for (let t = 0; t < nTris; ++t) {
          expanded[t * 3 + 0] = t + 2;
          expanded[t * 3 + 1] = 0;
          expanded[t * 3 + 2] = t + 1;
        }
      }
      if (expanded.length > 0) {
        const rotBuf = this.#device.createBuffer({size: expanded.byteLength, usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST});
        this.#device.queue.writeBuffer(rotBuf, 0, expanded);
        this.#activePass.setIndexBuffer(rotBuf, 'uint32');
        this.#activePass.drawIndexed(expanded.length, instanceCount, 0, firstVertex, firstInstance);
      }
      return 0;
    }
    if (p.isTriangleFan && vertexCount >= 3) {
      const fanIb = this.#getTriangleFanIndexBuffer(vertexCount);
      this.#activePass.setIndexBuffer(fanIb, 'uint32');
      this.#activePass.drawIndexed((vertexCount - 2) * 3, instanceCount, 0, firstVertex, firstInstance);
      return 0;
    }
    if (p.isWireframe && vertexCount >= 3) {
      const nTris = Math.floor(vertexCount / 3);
      const wireIb = this.#getWireframeIndexBuffer(nTris * 3);
      this.#activePass.setIndexBuffer(wireIb, 'uint32');
      this.#activePass.drawIndexed(nTris * 6, instanceCount, 0, firstVertex, firstInstance);
      return 0;
    }
    if (p.hasDivisor && (instanceCount > 1 || firstInstance > 0) && !pipeObj.ptExpanded && !p.isTriangleFan) {
      for (let inst = 0; inst < instanceCount; ++inst) {
        if (p.hasDrawParams) {
          const instBindings = this.#attachDrawParams(bindings, firstInstance, firstVertex, firstInstance + inst);
          this.#bindGraphicsResources(this.#activePass, pipeObj, instBindings);
        }
        for (let i = 0; i < vertexBufIds.length; ++i) {
          const vb = vertexBufIds[i];
          const vid = typeof vb === 'object' && vb !== null ? vb.id : vb;
          const baseOff = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
          const b = this.#buffers.get(vid);
          if (!b) continue;
          const vm = p.vbMeta?.[i];
          let stepOff = 0;
          if (vm && vm.stepMode === 'instance') {
            const absInst = firstInstance + inst;
            const idx = vm.divisor > 1 ? Math.floor(absInst / vm.divisor) : absInst;
            stepOff = idx * vm.stride;
          }
          this.#bindVertexBuffer(i, b, baseOff + stepOff, vm);
        }
        this.#activePass.draw(vertexCount, 1, firstVertex, 0);
      }
      return 0;
    }
    if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
      const ref0 = (!pipeObj.backFacePipeline && pipeObj.pipeDesc?.primitive?.cullMode === 'front')
        ? this.#pendingStencilRefBack
        : this.#pendingStencilRefFront;
      this.#activePass.setStencilReference(ref0);
    }
    this.#ensureOccQueryActive();
    this.#activePass.draw(vertexCount, instanceCount, firstVertex, firstInstance);
    if (pipeObj.backFacePipeline) {
      this.#activePass.setPipeline(pipeObj.backFacePipeline);
      this.#passPipeline = pipeObj.backFacePipeline;
      this.#passBindGroups.length = 0;
      if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
        this.#activePass.setStencilReference(this.#pendingStencilRefBack);
      }
      if (pipeObj.usedBindings?.size) {
        this.#bindGraphicsResources(this.#activePass, {...pipeObj, id: `${pipeObj.id}:back`, gen: `${pipeObj.gen ?? pipeObj.id}:back`, pipeline: pipeObj.backFacePipeline}, drawBindings);
      }
      this.#ensureOccQueryActive();
    this.#activePass.draw(vertexCount, instanceCount, firstVertex, firstInstance);
      this.#activePass.setPipeline(pipeObj.pipeline);
      this.#passPipeline = pipeObj.pipeline;
      this.#passBindGroups.length = 0;
      if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
        this.#activePass.setStencilReference(this.#pendingStencilRefFront);
      }
    }
    return 0;
  }

  drawIndexed(pipeId, indexCount, instanceCount = 1, firstIndex = 0, vertexOffset = 0, firstInstance = 0, indexBufId = 0, indexFormat = 'uint32', vertexBufIds = [], bindings = [], indexOffset = 0) {
    const p = this.#pipelines.get(pipeId);
    const ib = this.#buffers.get(indexBufId);
    if (!p || !ib || !this.#activePass) return -22;
    if (p.cullAll) return 0;
    const pipeObj = this.#resolveGraphicsPipeline(p, indexFormat, bindings, vertexBufIds);
    if (this.#passPipeline !== pipeObj.pipeline) {
      this.#activePass.setPipeline(pipeObj.pipeline);
      this.#passPipeline = pipeObj.pipeline;
      this.#passBindGroups.length = 0;
    }
    if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
      const bc = this.#pendingBlendConst;
      this.#activePass.setBlendConstant(p.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
    }
    let drawBindings = bindings;
    if (p.hasDrawParams) {
      drawBindings = this.#attachDrawParams(drawBindings, firstInstance, vertexOffset);
    }
    if (pipeObj.ptExpanded) {
      if (!this.#ptVpBuf) {
        const ptId = 0x7ffffffe;
        this.createBuffer(ptId, 32);
        this.#ptVpBuf = ptId;
      }
      const vpW = this.#pendingViewport ? Math.abs(this.#pendingViewport.w) : (this.#activePassWidth || 1);
      const vpH = this.#pendingViewport ? Math.abs(this.#pendingViewport.h) : (this.#activePassHeight || 1);
      const useShadowIdx = Boolean(ib.shadow && indexCount > 0 && indexCount <= 65536);
      const ptVc = useShadowIdx ? 0xFFFFFFFF : Math.max(1, indexCount);
      const raw = new ArrayBuffer(32);
      new Float32Array(raw, 0, 4).set([vpW, vpH, this.#viewportYFlip ? -1.0 : 1.0, 0]);
      const ptFi = typeof firstInstance === 'number' ? firstInstance : 0;
      const ptFv = useShadowIdx ? 0 : (typeof vertexOffset === 'number' ? vertexOffset : 0);
      new Uint32Array(raw, 16, 4).set([ptFi >>> 0, ptFv >>> 0, ptVc >>> 0, 0]);
      const pb = this.#buffers.get(this.#ptVpBuf);
      if (pb) this.#device.queue.writeBuffer(pb.gpu, 0, raw);
      drawBindings = [...(drawBindings || []), {binding: ((3 << 16) | 31) >>> 0, bufId: this.#ptVpBuf, offset: 0, range: 32}];
    }
    this.#prepareInputAttachmentCopies(pipeObj, drawBindings);
    drawBindings = this.#prepareTexelBufferUnpacks(this.#activeEnc, drawBindings, pipeObj);
    this.#bindGraphicsResources(this.#activePass, pipeObj, drawBindings);
    for (let i = 0; i < vertexBufIds.length; ++i) {
      const vb = vertexBufIds[i];
      const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
      const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
      const b = this.#buffers.get(id);
      if (b) this.#bindVertexBuffer(i, b, off, p.vbMeta?.[i]);
    }
    if (p.extraVbCopies?.length) {
      for (const ec of p.extraVbCopies) {
        const vb = vertexBufIds[ec.srcSlot];
        const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
        const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
        const b = this.#buffers.get(id);
        if (b) this.#bindVertexBuffer(ec.dstSlot, b, off + ec.extraOffset, p.vbMeta?.[ec.dstSlot]);
      }
    }
    if (pipeObj.ptExpanded) {
      this.#ensureOccQueryActive();
      const insts = Math.max(1, instanceCount);
      if (ib.shadow && indexCount > 0 && indexCount <= 65536) {
        const isU16 = indexFormat === 'uint16';
        const elemBytes = isU16 ? 2 : 4;
        const dv = new DataView(ib.shadow.buffer, ib.shadow.byteOffset, ib.shadow.byteLength);
        for (let k = 0; k < indexCount; ++k) {
          const off = indexOffset + (firstIndex + k) * elemBytes;
          if (off + elemBytes > ib.shadow.byteLength) break;
          const rawIdx = isU16 ? dv.getUint16(off, true) : dv.getUint32(off, true);
          const vIdx = (rawIdx + vertexOffset) >>> 0;
          this.#activePass.draw(6, insts, 0, vIdx);
        }
      } else {
        this.#activePass.draw(6, indexCount * insts, 0, vertexOffset >>> 0);
      }
      return 0;
    }
    if (p.flatLastMode && indexCount >= ((p.flatLastMode === 'line-list' || p.flatLastMode === 'line-strip') ? 2 : 3) && ib.shadow) {
      const isU16 = indexFormat === 'uint16';
      const elemBytes = isU16 ? 2 : 4;
      const dv = new DataView(ib.shadow.buffer, ib.shadow.byteOffset, ib.shadow.byteLength);
      const readIdx = k => {
        const off = (firstIndex + k) * elemBytes;
        if (off + elemBytes > ib.shadow.byteLength) return 0;
        return isU16 ? dv.getUint16(off, true) : dv.getUint32(off, true);
      };
      let expanded;
      if (p.flatLastMode === 'line-list') {
        const nSegs = Math.floor(indexCount / 2);
        expanded = new Uint32Array(nSegs * 2);
        for (let s = 0; s < nSegs; ++s) {
          expanded[s * 2 + 0] = readIdx(s * 2 + 1);
          expanded[s * 2 + 1] = readIdx(s * 2 + 0);
        }
      } else if (p.flatLastMode === 'line-strip') {
        const nSegs = indexCount - 1;
        expanded = new Uint32Array(nSegs * 2);
        for (let s = 0; s < nSegs; ++s) {
          expanded[s * 2 + 0] = readIdx(s + 1);
          expanded[s * 2 + 1] = readIdx(s);
        }
      } else if (p.flatLastMode === 'tri-list') {
        const nTris = Math.floor(indexCount / 3);
        expanded = new Uint32Array(nTris * 3);
        for (let t = 0; t < nTris; ++t) {
          expanded[t * 3 + 0] = readIdx(t * 3 + 2);
          expanded[t * 3 + 1] = readIdx(t * 3 + 0);
          expanded[t * 3 + 2] = readIdx(t * 3 + 1);
        }
      } else if (p.flatLastMode === 'tri-strip') {
        const nTris = indexCount - 2;
        expanded = new Uint32Array(nTris * 3);
        for (let t = 0; t < nTris; ++t) {
          const i0 = readIdx(t), i1 = readIdx(t + 1), i2 = readIdx(t + 2);
          expanded[t * 3 + 0] = i2;
          expanded[t * 3 + 1] = (t & 1) ? i1 : i0;
          expanded[t * 3 + 2] = (t & 1) ? i0 : i1;
        }
      } else {
        const nTris = indexCount - 2;
        expanded = new Uint32Array(nTris * 3);
        const i0 = readIdx(0);
        for (let t = 0; t < nTris; ++t) {
          expanded[t * 3 + 0] = readIdx(t + 2);
          expanded[t * 3 + 1] = i0;
          expanded[t * 3 + 2] = readIdx(t + 1);
        }
      }
      if (expanded.length > 0) {
        const rotBuf = this.#device.createBuffer({size: expanded.byteLength, usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST});
        this.#device.queue.writeBuffer(rotBuf, 0, expanded);
        this.#activePass.setIndexBuffer(rotBuf, 'uint32');
        this.#activePass.drawIndexed(expanded.length, instanceCount, 0, vertexOffset, firstInstance);
      }
      return 0;
    }
    if (p.isTriangleFan && indexCount >= 3 && ib.shadow) {
      const nTris = indexCount - 2;
      const expanded = new Uint32Array(nTris * 3);
      const isU16 = indexFormat === 'uint16';
      const elemBytes = isU16 ? 2 : 4;
      const dv = new DataView(ib.shadow.buffer, ib.shadow.byteOffset, ib.shadow.byteLength);
      const readIdx = k => {
        const off = (firstIndex + k) * elemBytes;
        if (off + elemBytes > ib.shadow.byteLength) return 0;
        return isU16 ? dv.getUint16(off, true) : dv.getUint32(off, true);
      };
      const i0 = readIdx(0);
      for (let t = 0; t < nTris; ++t) {
        // Preserve winding while placing v_{t+1} first (Vulkan TRIANGLE_FAN provoking vertex).
        expanded[t * 3 + 0] = readIdx(t + 1);
        expanded[t * 3 + 1] = readIdx(t + 2);
        expanded[t * 3 + 2] = i0;
      }
      const fanBuf = this.#device.createBuffer({
        size: expanded.byteLength,
        usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
      });
      this.#device.queue.writeBuffer(fanBuf, 0, expanded);
      this.#activePass.setIndexBuffer(fanBuf, 'uint32');
      this.#activePass.drawIndexed(nTris * 3, instanceCount, 0, vertexOffset, firstInstance);
      return 0;
    }
    ib.encGen = this.#encGen;
    this.#activePass.setIndexBuffer(ib.gpu, indexFormat);
    if (p.hasDivisor && (instanceCount > 1 || firstInstance > 0)) {
      for (let inst = 0; inst < instanceCount; ++inst) {
        if (p.hasDrawParams) {
          const instBindings = this.#attachDrawParams(bindings, firstInstance, vertexOffset, firstInstance + inst);
          this.#bindGraphicsResources(this.#activePass, pipeObj, instBindings);
        }
        for (let i = 0; i < vertexBufIds.length; ++i) {
          const vb = vertexBufIds[i];
          const vid = typeof vb === 'object' && vb !== null ? vb.id : vb;
          const baseOff = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
          const b = this.#buffers.get(vid);
          if (!b) continue;
          const vm = p.vbMeta?.[i];
          let stepOff = 0;
          if (vm && vm.stepMode === 'instance') {
            const absInst = firstInstance + inst;
            const idx = vm.divisor > 1 ? Math.floor(absInst / vm.divisor) : absInst;
            stepOff = idx * vm.stride;
          }
          this.#bindVertexBuffer(i, b, baseOff + stepOff, vm);
        }
        this.#activePass.drawIndexed(indexCount, 1, firstIndex, vertexOffset, 0);
      }
      return 0;
    }
    if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
      const ref0 = (!pipeObj.backFacePipeline && pipeObj.pipeDesc?.primitive?.cullMode === 'front')
        ? this.#pendingStencilRefBack
        : this.#pendingStencilRefFront;
      this.#activePass.setStencilReference(ref0);
    }
    this.#ensureOccQueryActive();
    this.#activePass.drawIndexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
    if (pipeObj.backFacePipeline) {
      this.#activePass.setPipeline(pipeObj.backFacePipeline);
      this.#passPipeline = pipeObj.backFacePipeline;
      this.#passBindGroups.length = 0;
      if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
        this.#activePass.setStencilReference(this.#pendingStencilRefBack);
      }
      if (pipeObj.usedBindings?.size) {
        this.#bindGraphicsResources(this.#activePass, {...pipeObj, id: `${pipeObj.id}:back`, gen: `${pipeObj.gen ?? pipeObj.id}:back`, pipeline: pipeObj.backFacePipeline}, drawBindings);
      }
      this.#ensureOccQueryActive();
    this.#activePass.drawIndexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
      this.#activePass.setPipeline(pipeObj.pipeline);
      this.#passPipeline = pipeObj.pipeline;
      this.#passBindGroups.length = 0;
      if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
        this.#activePass.setStencilReference(this.#pendingStencilRefFront);
      }
    }
    return 0;
  }

  drawIndirect(pipeId, indBufId, indOff = 0, drawCount = 1, stride = 16, vertexBufIds = [], bindings = []) {
    const p = this.#pipelines.get(pipeId);
    const indBuf = this.#buffers.get(indBufId);
    if (!p || !indBuf || !this.#activePass || !drawCount) return 0;
    if (p.cullAll) return 0;
    if (drawCount > 1 && p.hasDrawParams) {
      const step = stride >= 16 ? stride : 16;
      for (let i = 0; i < drawCount; ++i) {
        const off = indOff + i * step;
        if (off + 16 <= (indBuf.gpuSize ?? indBuf.size)) {
          this.drawIndirect(pipeId, indBufId, off, 1, step, vertexBufIds, bindings);
        }
      }
      return 0;
    }
    const pipeObj = this.#resolveGraphicsPipeline(p, null, bindings, vertexBufIds);
    if (this.#passPipeline !== pipeObj.pipeline) {
      this.#activePass.setPipeline(pipeObj.pipeline);
      this.#passPipeline = pipeObj.pipeline;
      this.#passBindGroups.length = 0;
    }
    if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
      const bc = this.#pendingBlendConst;
      this.#activePass.setBlendConstant(p.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
    }
    let drawBindings = bindings;
    if (p.hasDrawParams) {
      drawBindings = this.#attachDrawParams(drawBindings, 0, 0);
      const dpEntry = drawBindings[drawBindings.length - 1];
      const dpBuf = this.#buffers.get(dpEntry.bufId);
      if (dpBuf && this.#activePass && this.#activeEnc && this.#activeRpLoadDesc && indOff + 16 <= (indBuf.gpuSize ?? indBuf.size)) {
        // GPU-copy firstInstance (offset +12 in VkDrawIndirectCommand) into _vmia_draw_params.x
        this.#activePass.end();
        this.#activeEnc.copyBufferToBuffer(indBuf.gpu, indOff + 12, dpBuf.gpu, dpEntry.offset, 4);
        this.#activePass = this.#activeEnc.beginRenderPass(this.#activeRpLoadDesc);
        this.#passPipeline = null;
        this.#passBindGroups.length = 0;
        if (this.#pendingViewport) this.#applyViewport(this.#pendingViewport);
        if (this.#pendingScissor) this.#applyScissor(this.#pendingScissor);
        if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
          this.#activePass.setStencilReference(this.#pendingStencilRef);
        }
        if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
          const bc = this.#pendingBlendConst;
          this.#activePass.setBlendConstant(p.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
        }
        this.#activePass.setPipeline(pipeObj.pipeline);
        this.#passPipeline = pipeObj.pipeline;
      }
    }
    if (pipeObj.ptExpanded) {
      if (!this.#ptVpBuf) {
        const ptId = 0x7ffffffe;
        this.createBuffer(ptId, 32);
        this.#ptVpBuf = ptId;
      }
      const vpW = this.#pendingViewport ? Math.abs(this.#pendingViewport.w) : (this.#activePassWidth || 1);
      const vpH = this.#pendingViewport ? Math.abs(this.#pendingViewport.h) : (this.#activePassHeight || 1);
      const ptVc = typeof vertexCount === 'number' ? Math.max(1, vertexCount) : (typeof indexCount === 'number' ? Math.max(1, indexCount) : 1);
      const raw = new ArrayBuffer(32);
      new Float32Array(raw, 0, 4).set([vpW, vpH, this.#viewportYFlip ? -1.0 : 1.0, 0]);
      const ptFi = typeof firstInstance === 'number' ? firstInstance : 0;
      const ptFv = typeof firstVertex === 'number' ? firstVertex : (typeof vertexOffset === 'number' ? vertexOffset : 0);
      new Uint32Array(raw, 16, 4).set([ptFi >>> 0, ptFv >>> 0, ptVc >>> 0, 0]);
      const pb = this.#buffers.get(this.#ptVpBuf);
      if (pb) this.#device.queue.writeBuffer(pb.gpu, 0, raw);
      drawBindings = [...(drawBindings || []), {binding: ((3 << 16) | 31) >>> 0, bufId: this.#ptVpBuf, offset: 0, range: 32}];
    }
    this.#prepareInputAttachmentCopies(pipeObj, drawBindings);
    drawBindings = this.#prepareTexelBufferUnpacks(this.#activeEnc, drawBindings, pipeObj);
    this.#bindGraphicsResources(this.#activePass, pipeObj, drawBindings);
    for (let i = 0; i < vertexBufIds.length; ++i) {
      const vb = vertexBufIds[i];
      const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
      const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
      const b = this.#buffers.get(id);
      if (b) this.#bindVertexBuffer(i, b, off, p.vbMeta?.[i]);
    }
    if (p.extraVbCopies?.length) {
      for (const ec of p.extraVbCopies) {
        const vb = vertexBufIds[ec.srcSlot];
        const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
        const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
        const b = this.#buffers.get(id);
        if (b) this.#bindVertexBuffer(ec.dstSlot, b, off + ec.extraOffset, p.vbMeta?.[ec.dstSlot]);
      }
    }
    if (pipeObj.ptExpanded) {
      this.#ensureOccQueryActive();
      const step = stride >= 16 ? stride : 16;
      if (indBuf.shadow) {
        const dv = new DataView(indBuf.shadow.buffer, indBuf.shadow.byteOffset, indBuf.shadow.byteLength);
        for (let i = 0; i < drawCount; ++i) {
          const off = indOff + i * step;
          if (off + 16 > indBuf.shadow.byteLength) break;
          const vc = dv.getUint32(off + 0, true);
          const ic = dv.getUint32(off + 4, true);
          const fv = dv.getUint32(off + 8, true);
          if (vc > 0 && ic > 0) this.#activePass.draw(6, vc * ic, 0, fv);
        }
      }
      return 0;
    }
    this.#ensureOccQueryActive();
    indBuf.encGen = this.#encGen;
    const step = stride >= 16 ? stride : 16;
    for (let i = 0; i < drawCount; ++i) {
      const off = indOff + i * step;
      if (off + 16 <= (indBuf.gpuSize ?? indBuf.size)) this.#activePass.drawIndirect(indBuf.gpu, off);
    }
    return 0;
  }

  drawIndexedIndirect(pipeId, indBufId, indOff = 0, drawCount = 1, stride = 20, indexBufId = 0, indexFormat = 'uint32', vertexBufIds = [], bindings = [], indexOffset = 0) {
    const p = this.#pipelines.get(pipeId);
    const indBuf = this.#buffers.get(indBufId);
    const ib = this.#buffers.get(indexBufId);
    if (!p || !indBuf || !ib || !this.#activePass || !drawCount) return 0;
    if (p.cullAll) return 0;
    if (drawCount > 1 && p.hasDrawParams) {
      const step = stride >= 20 ? stride : 20;
      for (let i = 0; i < drawCount; ++i) {
        const off = indOff + i * step;
        if (off + 20 <= (indBuf.gpuSize ?? indBuf.size)) {
          this.drawIndexedIndirect(pipeId, indBufId, off, 1, step, indexBufId, indexFormat, vertexBufIds, bindings, indexOffset);
        }
      }
      return 0;
    }
    const pipeObj = this.#resolveGraphicsPipeline(p, indexFormat, bindings, vertexBufIds);
    if (this.#passPipeline !== pipeObj.pipeline) {
      this.#activePass.setPipeline(pipeObj.pipeline);
      this.#passPipeline = pipeObj.pipeline;
      this.#passBindGroups.length = 0;
    }
    if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
      const bc = this.#pendingBlendConst;
      this.#activePass.setBlendConstant(p.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
    }
    let drawBindings = bindings;
    if (p.hasDrawParams) {
      drawBindings = this.#attachDrawParams(drawBindings, 0, 0);
      const dpEntry = drawBindings[drawBindings.length - 1];
      const dpBuf = this.#buffers.get(dpEntry.bufId);
      if (dpBuf && this.#activePass && this.#activeEnc && this.#activeRpLoadDesc && indOff + 20 <= (indBuf.gpuSize ?? indBuf.size)) {
        // GPU-copy firstInstance (+16 -> .x) and vertexOffset (+12 -> .y) in VkDrawIndexedIndirectCommand
        this.#activePass.end();
        this.#activeEnc.copyBufferToBuffer(indBuf.gpu, indOff + 16, dpBuf.gpu, dpEntry.offset, 4);
        this.#activeEnc.copyBufferToBuffer(indBuf.gpu, indOff + 12, dpBuf.gpu, dpEntry.offset + 4, 4);
        this.#activePass = this.#activeEnc.beginRenderPass(this.#activeRpLoadDesc);
        this.#passPipeline = null;
        this.#passBindGroups.length = 0;
        if (this.#pendingViewport) this.#applyViewport(this.#pendingViewport);
        if (this.#pendingScissor) this.#applyScissor(this.#pendingScissor);
        if (this.#pendingStencilRef !== null && typeof this.#activePass.setStencilReference === 'function') {
          this.#activePass.setStencilReference(this.#pendingStencilRef);
        }
        if (this.#pendingBlendConst && typeof this.#activePass.setBlendConstant === 'function') {
          const bc = this.#pendingBlendConst;
          this.#activePass.setBlendConstant(p.constAlphaColor ? {r: bc.a, g: bc.a, b: bc.a, a: bc.a} : bc);
        }
        this.#activePass.setPipeline(pipeObj.pipeline);
        this.#passPipeline = pipeObj.pipeline;
      }
    }
    if (pipeObj.ptExpanded) {
      if (!this.#ptVpBuf) {
        const ptId = 0x7ffffffe;
        this.createBuffer(ptId, 32);
        this.#ptVpBuf = ptId;
      }
      const vpW = this.#pendingViewport ? Math.abs(this.#pendingViewport.w) : (this.#activePassWidth || 1);
      const vpH = this.#pendingViewport ? Math.abs(this.#pendingViewport.h) : (this.#activePassHeight || 1);
      const ptVc = typeof vertexCount === 'number' ? Math.max(1, vertexCount) : (typeof indexCount === 'number' ? Math.max(1, indexCount) : 1);
      const raw = new ArrayBuffer(32);
      new Float32Array(raw, 0, 4).set([vpW, vpH, this.#viewportYFlip ? -1.0 : 1.0, 0]);
      const ptFi = typeof firstInstance === 'number' ? firstInstance : 0;
      const ptFv = typeof firstVertex === 'number' ? firstVertex : (typeof vertexOffset === 'number' ? vertexOffset : 0);
      new Uint32Array(raw, 16, 4).set([ptFi >>> 0, ptFv >>> 0, ptVc >>> 0, 0]);
      const pb = this.#buffers.get(this.#ptVpBuf);
      if (pb) this.#device.queue.writeBuffer(pb.gpu, 0, raw);
      drawBindings = [...(drawBindings || []), {binding: ((3 << 16) | 31) >>> 0, bufId: this.#ptVpBuf, offset: 0, range: 32}];
    }
    this.#prepareInputAttachmentCopies(pipeObj, drawBindings);
    drawBindings = this.#prepareTexelBufferUnpacks(this.#activeEnc, drawBindings, pipeObj);
    this.#bindGraphicsResources(this.#activePass, pipeObj, drawBindings);
    for (let i = 0; i < vertexBufIds.length; ++i) {
      const vb = vertexBufIds[i];
      const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
      const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
      const b = this.#buffers.get(id);
      if (b) this.#bindVertexBuffer(i, b, off, p.vbMeta?.[i]);
    }
    if (p.extraVbCopies?.length) {
      for (const ec of p.extraVbCopies) {
        const vb = vertexBufIds[ec.srcSlot];
        const id = typeof vb === 'object' && vb !== null ? vb.id : vb;
        const off = typeof vb === 'object' && vb !== null ? (vb.offset || 0) : 0;
        const b = this.#buffers.get(id);
        if (b) this.#bindVertexBuffer(ec.dstSlot, b, off + ec.extraOffset, p.vbMeta?.[ec.dstSlot]);
      }
    }
    if (pipeObj.ptExpanded) {
      this.#ensureOccQueryActive();
      const step = stride >= 20 ? stride : 20;
      if (indBuf.shadow) {
        const dv = new DataView(indBuf.shadow.buffer, indBuf.shadow.byteOffset, indBuf.shadow.byteLength);
        for (let i = 0; i < drawCount; ++i) {
          const off = indOff + i * step;
          if (off + 20 > indBuf.shadow.byteLength) break;
          const icnt = dv.getUint32(off + 0, true);
          const insts = dv.getUint32(off + 4, true);
          const voff = dv.getInt32(off + 12, true);
          if (icnt > 0 && insts > 0) this.#activePass.draw(6, icnt * insts, 0, voff >>> 0);
        }
      }
      return 0;
    }
    this.#ensureOccQueryActive();
    indBuf.encGen = this.#encGen;
    ib.encGen = this.#encGen;
    this.#activePass.setIndexBuffer(ib.gpu, indexFormat, indexOffset);
    const step = stride >= 20 ? stride : 20;
    for (let i = 0; i < drawCount; ++i) {
      const off = indOff + i * step;
      if (off + 20 <= (indBuf.gpuSize ?? indBuf.size)) this.#activePass.drawIndexedIndirect(indBuf.gpu, off);
    }
    return 0;
  }

  createComputePipeline(id, shaderId, entryPoint = 'main') {
    const sh = this.#shaders.get(shaderId);
    if (!sh) return -22;
    const hiRemap = this.#remapHighBindings([sh.wgsl]);
    const csWgsl = hiRemap.sources[0] || sh.wgsl;
    const csMod = (hiRemap.remap && csWgsl && csWgsl !== sh.wgsl)
      ? this.#device.createShaderModule({code: csWgsl})
      : sh.module;
    const pipeline = this.#device.createComputePipeline({
      layout: 'auto',
      compute: {module: csMod, entryPoint},
    });
    const usedBindings = new Map();
    const texDims = new Map();
    const uintTexBindings = new Set();
    const sintTexBindings = new Set();
    const arrayLenStorageBindings = new Set();
    const storageTexBindings = new Set();
    const storageTexFormats = new Map();
    if (csWgsl) {
      for (const m of csWgsl.matchAll(/@group\((\d+)\)\s+@binding\((\d+)\)\s+var(?:<([^>]+)>)?\s+(\w+)\s*:\s*([^;]+);/g)) {
        const refs = csWgsl.match(new RegExp(`\\b${m[4]}\\b`, 'g'));
        if (!refs || refs.length <= 1) continue;
        const space = (m[3] || '').trim();
        const ty = m[5].trim();
        const kind = ty.startsWith('texture_') ? 'texture' : ty.startsWith('sampler') ? 'sampler' : space.startsWith('uniform') ? 'uniform' : 'storage';
        usedBindings.set(`${m[1]}:${m[2]}`, kind);
        if (kind === 'texture') {
          if (ty.startsWith('texture_storage_')) {
            storageTexBindings.add(`${m[1]}:${m[2]}`);
            const fm = ty.match(/<\s*([a-z0-9_]+)\s*,/);
            if (fm) storageTexFormats.set(`${m[1]}:${m[2]}`, fm[1]);
          }
          if (ty.includes('<u32>') || ty.includes('uint,')) uintTexBindings.add(`${m[1]}:${m[2]}`);
          if (ty.includes('<i32>') || ty.includes('sint,')) sintTexBindings.add(`${m[1]}:${m[2]}`);
          const dm = ty.match(/^texture_(?:depth_|multisampled_|storage_)?(2d_array|cube_array|cube|3d|2d|1d)\b/);
          if (dm) texDims.set(`${m[1]}:${m[2]}`, dm[1].replace('_', '-'));
        } else if (kind === 'storage' && new RegExp(`arrayLength\\(\\s*\\(?&\\s*${m[4]}\\b`).test(csWgsl)) {
          arrayLenStorageBindings.add(`${m[1]}:${m[2]}`);
        }
      }
    }
    this.#pipelines.set(id, {id, gen: ++this.#pipeGen, pipeline, kind: 'compute', usedBindings, texDims, uintTexBindings, sintTexBindings, arrayLenStorageBindings, storageTexBindings, storageTexFormats, bindingRemap: hiRemap.remap, strictBindings: Boolean(sh.fromSpirv)});
    return 0;
  }

  destroyPipeline(id) {
    const p = this.#pipelines.get(id);
    if (p) {
      if (p.gen != null) {
        this.#evictBindGroups(`${p.gen}:`);
        this.#evictBindGroups(`${p.gen}|`);
      }
      if (p.variants) {
        for (const v of p.variants.values()) {
          if (v.gen != null) {
            this.#evictBindGroups(`${v.gen}:`);
            this.#evictBindGroups(`${v.gen}|`);
          }
        }
      }
      this.#pipelines.delete(id);
    }
  }

  dispatch(pipeId, gx, gy, gz, bindings, wake = null) {
    const p = this.#pipelines.get(pipeId);
    if (!p) return 0;
    this.flushFrame();
    const enc = this.#device.createCommandEncoder();
    bindings = this.#prepareTexelBufferUnpacks(enc, bindings, null);
    const pass = enc.beginComputePass();
    pass.setPipeline(p.pipeline);
    this.#passBindGroups.fill(null);
    this.#bindGraphicsResources(pass, p, bindings);
    if ((gx >>> 0) === 0xFFFFFFFF) {
      const indBuf = this.#buffers.get(gy >>> 0);
      if (indBuf && typeof pass.dispatchWorkgroupsIndirect === 'function') {
        pass.dispatchWorkgroupsIndirect(indBuf.gpu, gz >>> 0);
      }
    } else {
      pass.dispatchWorkgroups(gx, gy, gz);
    }
    pass.end();
    if (this.#pendingReinterpWritebacks && this.#pendingReinterpWritebacks.length > 0) {
      for (const wb of this.#pendingReinterpWritebacks) {
        enc.copyTextureToBuffer(
          {texture: wb.re.tex, mipLevel: 0, origin: [0, 0, 0]},
          {buffer: wb.re.buf, bytesPerRow: wb.bpr, rowsPerImage: wb.h},
          [wb.w, wb.h, wb.layers],
        );
        enc.copyBufferToTexture(
          {buffer: wb.re.buf, bytesPerRow: wb.bpr, rowsPerImage: wb.h},
          {texture: wb.img.texture, mipLevel: wb.bm, origin: [0, 0, wb.bl]},
          [wb.w, wb.h, wb.layers],
        );
      }
      this.#pendingReinterpWritebacks.length = 0;
    }
    this.#device.queue.submit([enc.finish()]);

    // Refresh shadow copies asynchronously for bound storage subranges (supports >4 MiB Zink slabs).
    for (const b of bindings) {
      if ((b.binding & 0x80000000) !== 0 || !b.bufId) continue;
      const g = (b.binding >>> 16) & 3;
      const slot = b.binding & 0xffff;
      if (p.strictBindings && p.usedBindings?.get(`${g}:${slot}`) !== 'storage') continue;
      const buf = this.#buffers.get(b.bufId);
      if (!buf) continue;
      buf.gpuWritten = true;
      buf.lastCpuStart = 0; buf.lastCpuEnd = 0;
      const off = Number(b.offset || 0) & ~3;
      const avail = Math.max(0, buf.size - off);
      const req = Number(b.range || 0);
      const len = Math.min(req > 0 ? req : avail, avail, 4 * 1024 * 1024);
      if (len <= 0) continue;
      this.#pendingReads++;
      this.readBuffer(b.bufId, off, len).then(data => {
        if (data && off + data.byteLength <= buf.shadow.byteLength) buf.shadow.set(data, off);
      }).catch(() => {}).finally(() => {
        this.#pendingReads--;
        if (this.#pendingReads === 0 && wake) wake();
      });
    }
    return 0;
  }

  async waitIdle() {
    await this.#device.queue.onSubmittedWorkDone();
    return 0;
  }

  // Wasm import module "vk" consumed by runtime/host/wasm/vk.c.
  imports(getMemory, wake) {
    this.#wake = wake;
    let cachedBuf = null;
    let cachedU8 = null;
    let cachedDv = null;
    const syncMem = () => {
      const buf = getMemory().buffer;
      if (buf !== cachedBuf) {
        cachedBuf = buf;
        cachedU8 = new Uint8Array(buf);
        cachedDv = new DataView(buf);
      }
    };
    const u8 = () => { syncMem(); return cachedU8; };
    const dv = () => { syncMem(); return cachedDv; };
    const scratchVbufs = [];
    const scratchVbufPool = [];
    const scratchBindings = [];
    const scratchBindPool = [];
    const decodeDrawArgs = (view, vbPtr, nvbuf, bindPtr, nbind) => {
      const nv = nvbuf >>> 0;
      scratchVbufs.length = nv;
      for (let i = 0; i < nv; ++i) {
        const base = (vbPtr >>> 0) + i * 8;
        let vb = scratchVbufPool[i];
        if (!vb) { vb = {id: 0, offset: 0}; scratchVbufPool[i] = vb; }
        vb.id = view.getUint32(base + 0, true);
        vb.offset = view.getUint32(base + 4, true);
        scratchVbufs[i] = vb;
      }
      const nb = nbind >>> 0;
      scratchBindings.length = nb;
      for (let i = 0; i < nb; ++i) {
        const base = (bindPtr >>> 0) + i * 24;
        let b = scratchBindPool[i];
        if (!b) { b = {binding: 0, bufId: 0, offset: 0, range: 0}; scratchBindPool[i] = b; }
        b.binding = view.getUint32(base + 0, true);
        b.bufId = view.getUint32(base + 4, true);
        b.offset = view.getUint32(base + 8, true) + view.getUint32(base + 12, true) * 0x100000000;
        b.range = view.getUint32(base + 16, true) + view.getUint32(base + 20, true) * 0x100000000;
        scratchBindings[i] = b;
      }
    };
    return {
      vk_available: () => 1,
      vk_get_device_info: outPtr => {
        const info = this.deviceInfo();
        const view = dv();
        view.setUint32(outPtr + 0, info.apiVersion, true);
        view.setUint32(outPtr + 4, info.vendorId, true);
        view.setUint32(outPtr + 8, info.deviceId, true);
        view.setUint32(outPtr + 12, info.deviceType, true);
        for (let i = 0; i < 3; i++) view.setUint32(outPtr + 16 + i * 4, info.maxWorkgroupCount[i], true);
        for (let i = 0; i < 3; i++) view.setUint32(outPtr + 28 + i * 4, info.maxWorkgroupSize[i], true);
        view.setUint32(outPtr + 40, info.maxWorkgroupInvocations, true);
        view.setUint32(outPtr + 44, info.maxPushConstantSize, true);
        view.setBigUint64(outPtr + 48, BigInt(info.memoryHeapSize), true);
        const nameBytes = UTF8_ENCODER.encode(info.deviceName).subarray(0, 255);
        u8().fill(0, outPtr + 56, outPtr + 56 + 256);
        u8().set(nameBytes, outPtr + 56);
        return 1;
      },
      vk_create_buffer: (id, sizeLo, sizeHi) => this.createBuffer(id >>> 0, (sizeHi >>> 0) * 0x100000000 + (sizeLo >>> 0)),
      vk_destroy_buffer: id => this.destroyBuffer(id >>> 0),
      vk_write_buffer: (id, offLo, offHi, dataPtr, len) => {
        const off = (offHi >>> 0) * 0x100000000 + (offLo >>> 0);
        const view = u8().subarray(dataPtr >>> 0, (dataPtr >>> 0) + (len >>> 0));
        return this.writeBuffer(id >>> 0, off, view);
      },
      vk_read_buffer: (id, offLo, offHi, outPtr, len) => {
        const b = this.#buffers.get(id >>> 0);
        if (!b) return -22;
        const off = (offHi >>> 0) * 0x100000000 + (offLo >>> 0);
        const n = len >>> 0;
        if (off + n > b.shadow.byteLength) return -22;
        u8().set(b.shadow.subarray(off, off + n), outPtr >>> 0);
        return 0;
      },
      vk_copy_buffer: (srcId, dstId, srcOff, dstOff, size) =>
        this.copyBuffer(srcId >>> 0, dstId >>> 0, srcOff >>> 0, dstOff >>> 0, size >>> 0, wake),
      vk_create_shader: (id, codePtr, codeBytes) => {
        const view = u8().subarray(codePtr >>> 0, (codePtr >>> 0) + (codeBytes >>> 0));
        return this.createShaderSPIRV(id >>> 0, view);
      },
      vk_destroy_shader: id => this.destroyShader(id >>> 0),
      vk_create_compute_pipeline: (pipeId, shaderId, entryPtr, entryLen) => {
        const entry = UTF8_DECODER.decode(u8().slice(entryPtr >>> 0, (entryPtr >>> 0) + (entryLen >>> 0))) || 'main';
        return this.createComputePipeline(pipeId >>> 0, shaderId >>> 0, entry);
      },
      vk_destroy_pipeline: id => this.destroyPipeline(id >>> 0),
      vk_dispatch: (pipeId, gx, gy, gz, bindPtr, nbind) => {
        const view = dv();
        const bindings = [];
        for (let i = 0; i < (nbind >>> 0); i++) {
          const base = (bindPtr >>> 0) + i * 24; // sizeof(VkWireBinding) = 24
          bindings.push({
            binding: view.getUint32(base + 0, true),
            bufId: view.getUint32(base + 4, true),
            offset: Number(view.getBigUint64(base + 8, true)),
            range: Number(view.getBigUint64(base + 16, true)),
          });
        }
        return this.dispatch(pipeId >>> 0, gx >>> 0, gy >>> 0, gz >>> 0, bindings, wake);
      },
      vk_wait_idle: () => { this.flushFrame(wake); return 0; },
      vk_create_image: (id, w, h, fmt, usage) => this.createImage(id >>> 0, w >>> 0, h >>> 0, fmt >>> 0, usage >>> 0),
      vk_destroy_image: id => this.destroyImage(id >>> 0),
      vk_create_sampler: (id, mag, min, au, av) => this.createSampler(id >>> 0, mag >>> 0, min >>> 0, au >>> 0, av >>> 0),
      vk_destroy_sampler: id => this.destroySampler(id >>> 0),
      vk_copy_buffer_to_image: (bid, iid, w, h, bpr, dx, dy, dz, mip) =>
        this.copyBufferToImage(bid >>> 0, iid >>> 0, w >>> 0, h >>> 0, bpr >>> 0, dx >>> 0, dy >>> 0, dz >>> 0, mip >>> 0),
      vk_copy_image_to_buffer: (iid, bid, x, y, w, h, bpr, off) =>
        this.copyImageToBuffer(iid >>> 0, bid >>> 0, x >>> 0, y >>> 0, w >>> 0, h >>> 0, bpr >>> 0, off >>> 0, wake),
      vk_create_graphics_pipeline: descPtr => {
        const view = dv();
        const p = descPtr >>> 0;
        const flags = view.getUint32(p + 28, true);
        const numVB = Math.min(view.getUint32(p + 32, true), 16);
        const numVA = Math.min(view.getUint32(p + 36, true), 16);
        const vkVertFmt = f => {
          switch (f) {
            case 9:   return 'unorm8x2'; // VK_FORMAT_R8_UNORM (padded)
            case 10:  return 'snorm8x2'; // VK_FORMAT_R8_SNORM (padded)
            case 11:  return 'uint8x2';  // VK_FORMAT_R8_USCALED (converted in VS)
            case 12:  return 'sint8x2';  // VK_FORMAT_R8_SSCALED (converted in VS)
            case 13:  return 'uint8x2';  // VK_FORMAT_R8_UINT (padded)
            case 14:  return 'sint8x2';  // VK_FORMAT_R8_SINT (padded)
            case 16:  return 'unorm8x2';
            case 17:  return 'snorm8x2';
            case 18:  return 'uint8x2';  // VK_FORMAT_R8G8_USCALED (converted in VS)
            case 19:  return 'sint8x2';  // VK_FORMAT_R8G8_SSCALED (converted in VS)
            case 20:  return 'uint8x2';
            case 21:  return 'sint8x2';
            case 23:  return 'unorm8x4'; // VK_FORMAT_R8G8B8_UNORM (3B stride repacked to 4B)
            case 24:  return 'snorm8x4'; // VK_FORMAT_R8G8B8_SNORM
            case 25:  return 'uint8x4';  // VK_FORMAT_R8G8B8_USCALED (converted in VS)
            case 26:  return 'sint8x4';  // VK_FORMAT_R8G8B8_SSCALED (converted in VS)
            case 27:  return 'uint8x4';  // VK_FORMAT_R8G8B8_UINT
            case 28:  return 'sint8x4';  // VK_FORMAT_R8G8B8_SINT
            case 37:  return 'unorm8x4';
            case 38:  return 'snorm8x4';
            case 39:  return 'uint8x4';  // VK_FORMAT_R8G8B8A8_USCALED (converted in VS)
            case 40:  return 'sint8x4';  // VK_FORMAT_R8G8B8A8_SSCALED (converted in VS)
            case 41:  return 'uint8x4';
            case 42:  return 'sint8x4';
            case 44:  return 'unorm8x4'; // VK_FORMAT_B8G8R8A8_UNORM (swizzled .bgra in VS)
            case 64:  return 'unorm10-10-10-2';
            case 65:  return 'uint32'; // VK_FORMAT_A2B10G10R10_SNORM_PACK32 (unpacked in VS)
            case 70:  return 'unorm16x2'; // VK_FORMAT_R16_UNORM (padded)
            case 71:  return 'snorm16x2'; // VK_FORMAT_R16_SNORM
            case 72:  return 'uint16x2';  // VK_FORMAT_R16_USCALED (converted in VS)
            case 73:  return 'sint16x2';  // VK_FORMAT_R16_SSCALED (converted in VS)
            case 74:  return 'uint16x2';  // VK_FORMAT_R16_UINT
            case 75:  return 'sint16x2';  // VK_FORMAT_R16_SINT
            case 76:  return 'float16x2'; // VK_FORMAT_R16_SFLOAT
            case 77:  return 'unorm16x2';
            case 78:  return 'snorm16x2';
            case 79:  return 'uint16x2';  // VK_FORMAT_R16G16_USCALED (converted in VS)
            case 80:  return 'sint16x2';  // VK_FORMAT_R16G16_SSCALED (converted in VS)
            case 81:  return 'uint16x2';
            case 82:  return 'sint16x2';
            case 83:  return 'float16x2';
            case 84:  return 'unorm16x4'; // VK_FORMAT_R16G16B16_UNORM (6B stride repacked to 8B)
            case 85:  return 'snorm16x4'; // VK_FORMAT_R16G16B16_SNORM
            case 86:  return 'uint16x4';  // VK_FORMAT_R16G16B16_USCALED (converted in VS)
            case 87:  return 'sint16x4';  // VK_FORMAT_R16G16B16_SSCALED (converted in VS)
            case 88:  return 'uint16x4';  // VK_FORMAT_R16G16B16_UINT
            case 89:  return 'sint16x4';  // VK_FORMAT_R16G16B16_SINT
            case 90:  return 'float16x4'; // VK_FORMAT_R16G16B16_SFLOAT
            case 91:  return 'unorm16x4';
            case 92:  return 'snorm16x4';
            case 93:  return 'uint16x4';  // VK_FORMAT_R16G16B16A16_USCALED (converted in VS)
            case 94:  return 'sint16x4';  // VK_FORMAT_R16G16B16A16_SSCALED (converted in VS)
            case 95:  return 'uint16x4';
            case 96:  return 'sint16x4';
            case 97:  return 'float16x4';
            case 98:  return 'uint32';
            case 99:  return 'sint32';
            case 100: return 'float32';
            case 101: return 'uint32x2';
            case 102: return 'sint32x2';
            case 103: return 'float32x2';
            case 104: return 'uint32x3';
            case 105: return 'sint32x3';
            case 106: return 'float32x3';
            case 107: return 'uint32x4';
            case 108: return 'sint32x4';
            case 109: return 'float32x4';
            case 122: return 'uint32'; // VK_FORMAT_B10G11R11_UFLOAT_PACK32 (unpacked in VS)
            default:  return 'float32x4';
          }
        };
        const bySlot = new Map();
        for (let i = 0; i < numVB; ++i) {
          const b = p + 40 + i * 12;
          const slot = view.getUint32(b + 0, true);
          const stride = view.getUint32(b + 4, true);
          const rate = view.getUint32(b + 8, true);
          bySlot.set(slot, {arrayStride: stride, stepMode: (rate & 1) === 1 ? 'instance' : 'vertex', divisor: rate >>> 8, attributes: []});
        }
        const bgraVertLocs = [];
        const snorm10VertLocs = [];
        const ufloat11VertLocs = [];
        const scaledVertLocs = [];
        const scaledInfo = f => (
          f === 11 || f === 72 ? {signed: false, comps: 1}
          : f === 12 || f === 73 ? {signed: true, comps: 1}
          : f === 18 || f === 79 ? {signed: false, comps: 2}
          : f === 19 || f === 80 ? {signed: true, comps: 2}
          : f === 25 || f === 86 ? {signed: false, comps: 3}
          : f === 26 || f === 87 ? {signed: true, comps: 3}
          : f === 39 || f === 93 ? {signed: false, comps: 4}
          : f === 40 || f === 94 ? {signed: true, comps: 4}
          : null
        );
        for (let i = 0; i < numVA; ++i) {
          const a = p + 136 + i * 16;
          const loc = view.getUint32(a + 0, true);
          const slot = view.getUint32(a + 4, true);
          const fmt = view.getUint32(a + 8, true);
          const off = view.getUint32(a + 12, true);
          if (fmt === 44) bgraVertLocs.push(loc);
          if (fmt === 65) snorm10VertLocs.push(loc);
          if (fmt === 122) ufloat11VertLocs.push(loc);
          const si = scaledInfo(fmt);
          if (si) scaledVertLocs.push({loc, ...si});
          let entry = bySlot.get(slot);
          if (!entry) {
            entry = {arrayStride: 16, stepMode: 'vertex', attributes: []};
            bySlot.set(slot, entry);
          }
          entry.attributes.push({shaderLocation: loc, format: vkVertFmt(fmt), offset: off});
        }
        const maxSlot = bySlot.size ? Math.max(...bySlot.keys()) : -1;
        const vertexBuffers = [];
        for (let s = 0; s <= maxSlot; ++s) {
          vertexBuffers.push(bySlot.get(s) || {arrayStride: 4, stepMode: 'vertex', attributes: []});
        }
        const frontFace = view.getUint32(p + 392, true);
        const depthCompareOp = view.getUint32(p + 396, true);
        const colorCount = Math.min(view.getUint32(p + 400, true) || 1, 4);
        const colorFormats = [];
        const blendStates = [];
        const hasExtColor = view.getUint32(p + 400, true) > 0;
        for (let i = 0; i < colorCount; ++i) {
          colorFormats.push(hasExtColor ? view.getUint32(p + 404 + i * 4, true) : view.getUint32(p + 12, true));
          if (hasExtColor) {
            const b = p + 420 + i * 8;
            blendStates.push({
              blendEnable: view.getUint8(b + 0) !== 0,
              srcColorFactor: view.getUint8(b + 1),
              dstColorFactor: view.getUint8(b + 2),
              colorBlendOp: view.getUint8(b + 3),
              srcAlphaFactor: view.getUint8(b + 4),
              dstAlphaFactor: view.getUint8(b + 5),
              alphaBlendOp: view.getUint8(b + 6),
              writeMask: view.getUint8(b + 7),
            });
          }
        }
        const stencilEnable = view.getUint32(p + 452, true) !== 0;
        const stencilReadMask = view.getUint32(p + 456, true);
        const stencilWriteMask = view.getUint32(p + 460, true);
        const readFace = off => ({
          failOp: view.getUint8(off + 0),
          passOp: view.getUint8(off + 1),
          depthFailOp: view.getUint8(off + 2),
          compareOp: view.getUint8(off + 3),
        });
        return this.createGraphicsPipeline(view.getUint32(p + 0, true), {
          vsShaderId: view.getUint32(p + 4, true),
          fsShaderId: view.getUint32(p + 8, true),
          colorFormat: view.getUint32(p + 12, true),
          depthFormat: view.getUint32(p + 16, true),
          topology: view.getUint32(p + 20, true),
          cullMode: view.getUint32(p + 24, true),
          frontFace,
          blend: Boolean(flags & 1),
          depthTest: Boolean(flags & 2),
          depthWrite: Boolean(flags & 4),
          sampleCount: (flags & 8) ? 4 : 1,
          depthOnly: Boolean(flags & 16),
          alphaToCoverage: Boolean(flags & 256),
          polygonModeLine: Boolean(flags & 512),
          depthClamp: Boolean(flags & 1024),
          provokingVertexLast: Boolean(flags & 65536),
          sampleMask: (flags & 2048) ? ((flags >>> 12) & 0xF) : undefined,
          depthCompareOp: (flags & 2) ? depthCompareOp : undefined,
          colorCount,
          colorFormats,
          blendStates: hasExtColor ? blendStates : null,
          stencilEnable,
          stencilReadMask,
          stencilWriteMask,
          stencilFront: stencilEnable ? readFace(p + 464) : null,
          stencilBack: stencilEnable ? readFace(p + 468) : null,
          depthBiasConst: view.getFloat32(p + 472, true),
          depthBiasSlope: view.getFloat32(p + 476, true),
          vertexBuffers,
          bgraVertLocs: bgraVertLocs.length > 0 ? bgraVertLocs : null,
          snorm10VertLocs: snorm10VertLocs.length > 0 ? snorm10VertLocs : null,
          ufloat11VertLocs: ufloat11VertLocs.length > 0 ? ufloat11VertLocs : null,
          scaledVertLocs: scaledVertLocs.length > 0 ? scaledVertLocs : null,
        });
      },
      vk_begin_render_pass: rpPtr => {
        const view = dv();
        const p = rpPtr >>> 0;
        const flags = view.getUint32(p + 8, true);
        const readClearColor = base => ({
          r: view.getFloat32(base + 0, true),
          g: view.getFloat32(base + 4, true),
          b: view.getFloat32(base + 8, true),
          a: view.getFloat32(base + 12, true),
          i: [view.getInt32(base + 0, true), view.getInt32(base + 4, true), view.getInt32(base + 8, true), view.getInt32(base + 12, true)],
          u: [view.getUint32(base + 0, true), view.getUint32(base + 4, true), view.getUint32(base + 8, true), view.getUint32(base + 12, true)],
        });
        const clearColor = (flags & 1) ? readClearColor(p + 12) : null;
        const clearDepth = (flags & 2) ? view.getFloat32(p + 28, true) : null;
        const colorCount = Math.min(view.getUint32(p + 32, true), 4);
        const clearStencil = (flags & 4) ? view.getUint32(p + 36, true) : null;
        let extraColors = null;
        if (colorCount > 1) {
          const mask = view.getUint32(p + 52, true);
          extraColors = [];
          for (let i = 1; i < colorCount; ++i) {
            const imgId = view.getUint32(p + 40 + (i - 1) * 4, true);
            const co = p + 56 + (i - 1) * 16;
            const cc = (mask & (1 << i)) ? readClearColor(co) : null;
            const mip = (mask >>> (i * 8)) & 0xF;
            const layer = (mask >>> (i * 8 + 4)) & 0xF;
            extraColors.push({imgId, mip, layer, clearColor: cc});
          }
        }
        const rtSub = (flags & 0x3FFFF00) ? {
          c0Mip: (flags >>> 8) & 0xF,
          c0Layer: (flags >>> 12) & 0xF,
          dMip: (flags >>> 16) & 0xF,
          dLayer: (flags >>> 20) & 0xF,
          c0Srgb: (flags & (1 << 25)) ? ((flags >>> 24) & 1) : undefined,
        } : null;
        return this.beginRenderPass(view.getUint32(p + 0, true), view.getUint32(p + 4, true), clearColor, clearDepth, extraColors, clearStencil, rtSub);
      },
      vk_end_render_pass: () => { this.endRenderPass(); },
      vk_draw: (pid, vcnt, icnt, fv, fi, vbPtr, nvbuf, bindPtr, nbind) => {
        decodeDrawArgs(dv(), vbPtr, nvbuf, bindPtr, nbind);
        return this.draw(pid >>> 0, vcnt >>> 0, icnt >>> 0, fv >>> 0, fi >>> 0, scratchVbufs, scratchBindings);
      },
      vk_draw_indexed: (pid, ic, inst, fi, voff, finst, ibuf, itype, vbPtr, nvbuf, bindPtr, nbind) => {
        decodeDrawArgs(dv(), vbPtr, nvbuf, bindPtr, nbind);
        return this.drawIndexed(pid >>> 0, ic >>> 0, inst >>> 0, fi >>> 0, voff | 0, finst >>> 0, ibuf >>> 0, itype === 0 ? 'uint16' : 'uint32', scratchVbufs, scratchBindings);
      },
      vk_draw_indirect: (pid, indBuf, offLo, offHi, cnt, stride, vbPtr, nvbuf, bindPtr, nbind) => {
        decodeDrawArgs(dv(), vbPtr, nvbuf, bindPtr, nbind);
        const off = (offHi >>> 0) * 0x100000000 + (offLo >>> 0);
        return this.drawIndirect(pid >>> 0, indBuf >>> 0, off, cnt >>> 0, stride >>> 0, scratchVbufs, scratchBindings);
      },
      vk_draw_indexed_indirect: (pid, indBuf, offLo, offHi, cnt, stride, ibuf, itype, vbPtr, nvbuf, bindPtr, nbind) => {
        decodeDrawArgs(dv(), vbPtr, nvbuf, bindPtr, nbind);
        const off = (offHi >>> 0) * 0x100000000 + (offLo >>> 0);
        const idxFmt = (itype & 1) === 0 ? 'uint16' : 'uint32';
        const idxOff = (itype & ~1) >>> 0;
        return this.drawIndexedIndirect(pid >>> 0, indBuf >>> 0, off, cnt >>> 0, stride >>> 0, ibuf >>> 0, idxFmt, scratchVbufs, scratchBindings, idxOff);
      },
      vk_async_pending: () => (this.#pendingReads > 0 ? 1 : 0),
      vk_export_image: (iid, rid) => this.exportImage(iid >>> 0, rid >>> 0),
      vk_set_viewport: (x, y, w, h, minD, maxD) => this.setViewport(x, y, w, h, minD, maxD),
      vk_set_scissor: (x, y, w, h) => this.setScissor(x | 0, y | 0, w >>> 0, h >>> 0),
      vk_set_stencil_ref: ref => this.setStencilRef(ref >>> 0),
      vk_set_blend_constants: (r, g, b, a) => this.setBlendConstants(r, g, b, a),
      vk_set_depth_bias: (c, cl, s) => this.setDepthBias(c, cl, s),
      vk_blit_image: (s, d, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, f) =>
        this.blitImage(s >>> 0, d >>> 0, sx0 | 0, sy0 | 0, sx1 | 0, sy1 | 0, dx0 | 0, dy0 | 0, dx1 | 0, dy1 | 0, f >>> 0),
      vk_resolve_image: (s, d, w, h) => this.resolveImage(s >>> 0, d >>> 0, w >>> 0, h >>> 0, wake),
    };
  }
}
