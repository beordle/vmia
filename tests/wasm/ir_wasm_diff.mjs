// Runs ir_wasm_diff.wasm (ir_wasm_diff.c) in Node: WASI for its output and the file it reads, and
// the import that compiles each module the IR's back end makes against the program's own memory
// and table (arch/ir/wasm.h, "The module").
//
//   node ir_wasm_diff.mjs ir_wasm_diff.wasm ARG...   (a file argument is read through /host)

import { readFileSync } from 'node:fs';
import { WASI } from 'node:wasi';
import { JIT_GATE } from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, ...args] = process.argv.slice(2);
const wasi = new WASI({ version: 'preview1', args: ['ir_wasm_diff', ...args], env: process.env, preopens: { '/host': '/' }, returnOnExit: true });
const blocksPerModule = 12; // MAX_BLOCKS
let instance, table;

// The initial size of the table a module imports: from its import section.
function tableMinimum(bytes) {
    let at = 8;
    const leb = () => {
        let result = 0, shift = 0, byte;
        do {
            byte = bytes[at++];
            result += (byte & 0x7f) * 2 ** shift;
            shift += 7;
        } while (byte & 0x80);
        return result;
    };
    const name = () => {
        const n = leb();
        at += n;
    };
    while (at < bytes.length) {
        const id = bytes[at++], size = leb(), end = at + size;
        if (id === 2) {
            for (let count = leb(); count > 0; --count) {
                name(), name();
                const kind = bytes[at++];
                if (kind === 1) {
                    at += 2; // the element type, the limits' flags
                    return leb();
                }
                if (kind === 0) leb();
                else if (kind === 2) { const flags = bytes[at++]; leb(); if (flags & 1) leb(); }
                else if (kind === 3) at += 2;
            }
        }
        at = end;
    }
    return 0;
}
// The branch hints of a module (arch/ir/wasm.h, "Branch hints"): an engine ignores a section that is
// wrong, and nothing would say so. Each names an `if` of a function of the module, in their order.
let hinted = 0;
function checkHints(module, bytes) {
    const [section, more] = WebAssembly.Module.customSections(module, 'metadata.code.branch_hint');
    if (!section) return;
    const reader = (b, at) => ({ at, leb() {
        for (let result = 0, scale = 1; ; scale *= 128) {
            const byte = b[this.at++];
            result += (byte & 0x7f) * scale;
            if (!(byte & 0x80)) return result;
        }
    } });
    let imported = 0, code = 0;
    for (const i of WebAssembly.Module.imports(module)) imported += i.kind === 'function';
    const bodies = [];
    const m = reader(bytes, 8);
    while (m.at < bytes.length) {
        const id = bytes[m.at++], size = m.leb(), end = m.at + size;
        if (id === 0 && code) throw new Error('branch hints after the code section');
        if (id === 10) {
            code = 1;
            for (let n = m.leb(); n > 0; --n) {
                const length = m.leb();
                bodies.push([m.at, length]);
                m.at += length;
            }
        }
        m.at = end;
    }
    const hints = new Uint8Array(section), h = reader(hints, 0);
    let last = -1;
    for (let n = h.leb(); n > 0; --n) {
        const fn = h.leb(), body = bodies[fn - imported];
        if (more || fn <= last || !body) throw new Error(`branch hints of function ${fn}`);
        last = fn;
        let before = -1;
        for (let k = h.leb(); k > 0; --k) {
            const at = h.leb(), length = h.leb(), likely = hints[h.at++];
            if (at <= before || at >= body[1] || ![0x04, 0x0d].includes(bytes[body[0] + at]) || length !== 1 || likely > 1)
                throw new Error(`branch hint of function ${fn} at ${at}: no if or br_if there`);
            before = at;
            ++hinted;
        }
    }
    if (h.at !== hints.length) throw new Error('bytes after the branch hints');
}
let base = -1, gate;
const imports = {
    ...wasi.getImportObject(),
    vmia_test: {
        instantiate(ptr, size, at, count) {
            const e = { ...instance.exports, __indirect_function_table: table };
            const bytes = new Uint8Array(e.memory.buffer, ptr, size).slice();
            try {
                const module = new WebAssembly.Module(bytes);
                checkHints(module, bytes);
                const own = new WebAssembly.Instance(module, {
                    vmia: {
                        memory: e.memory,
                        table: e.__indirect_function_table,
                        base: new WebAssembly.Global({ value: 'i32', mutable: false }, at),
                        helper: e.ir_wasm_diff_helper,
                        op: e.ir_wasm_diff_op,
                        access: e.ir_wasm_diff_access,
                        tail: gate.tail,
                        jump: gate.jump,
                    },
                }).exports.t;
                // A detached module (IR_WASM_F_DETACHED): its blocks into the table as vmia.mjs puts them.
                if (own) {
                    if (own.length !== count) throw new Error(`a table of ${own.length} blocks, not ${count}`);
                    for (let i = 0; i < count; ++i) table.set(at + i, own.get(i));
                }
                return 0;
            } catch (error) {
                console.error(String(error));
                return -1;
            }
        },
    },
};
// The program imports its table (wasm-ld --import-table), so that it can grow: as big as the
// program asks, and the blocks' room after it.
const bytes = readFileSync(wasmPath);
table = new WebAssembly.Table({ element: 'anyfunc', initial: tableMinimum(bytes) });
imports.env = { ...imports.env, __indirect_function_table: table };
gate = new WebAssembly.Instance(new WebAssembly.Module(JIT_GATE), { vmia: { table } }).exports;
instance = new WebAssembly.Instance(new WebAssembly.Module(bytes), imports);
base = table.grow(blocksPerModule);
instance.exports.ir_wasm_diff_table(base);
process.exitCode = wasi.start(instance);
if (!process.exitCode) {
    console.log(`branch hints: ${hinted}, each at an if`);
    if (!hinted) process.exitCode = 1;
}
